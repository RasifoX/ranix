/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/termios_abi.h>
#include <kernel/vfs.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/ldisc.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/config.h>
#include <kernel/hal.h>
#include <kernel/fs/devfs.h>
#include <kernel/init.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <kernel/mm/vm.h>
#include <kernel/capabilities.h>
#include <kernel/poll.h>

/*
 * Unix98 pseudo-terminals. Opening /dev/ptmx allocates a master/slave pair and
 * returns the master; the slave is /dev/pts/N (N from TIOCGPTN). The two ends
 * are connected by a pair of ring buffers — master writes reach slave reads and
 * vice versa. The slave carries an N_TTY line discipline: master writes pass
 * through canonical line buffering (ICANON), echo, ERASE/^U editing, ^D EOF and
 * ISIG signal chars before a slave read sees them; slave writes get ONLCR output
 * processing on the way back to the master.
 *
 * Either end can carry another line discipline (TIOCSETD, kernel/tty/ldisc.c):
 * KISS on the slave of a pair whose master a software modem holds, or on the
 * master of one whose slave a program opens (kissattach /dev/ptmx). What the
 * other end writes then goes to the discipline as it is, and what the
 * discipline sends is what the other end reads. It stays until the master
 * closes, whoever has the slave open, as on Linux.
 */

vfs_fops_t *pts_fops_ptr(void);   /* the slave ops, defined below */
static void pty_test_gap(void);    /* test kernels: PR_RANIX_TEST_HOOK bit 2 */

/* The most pairs there may be (Linux's kernel.pty.max default is 4096); the
 * sysctl /proc/sys/kernel/pty/max lowers it. A pair is made the first time its
 * number is needed and is kept for reuse, never freed: a /dev/tty read or a
 * controlling-terminal pointer may still reach a pair a moment after its last
 * close, and memory that stays a pty can never be something else then. The
 * cost is the busiest moment's pairs, about 12 KB each. */
#define PTY_LIMIT CONFIG_PTY_MAX
#define PTS_MAJOR 136
#define PTY_BUF   4096

/* What one direction holds before a writer waits. Linux bounds this by its
 * tty buffer memory, not by a ring, so its depth moves a little with the
 * write sizes: a raw pty end took 13824 to 22048 bytes of output with nobody
 * reading, 20480 in 1-byte writes (Linux 5.15, measured). A ring here starts
 * at PTY_BUF inside the pair and moves to a larger heap buffer only while
 * that much is waiting, back again once it is read. */
#define PTY_PENDING_MAX 20480

typedef struct {
	uint8_t     *buf;            /* base, or a heap buffer while more waits */
	uint32_t     size, h, t;     /* holds size - 1; h == t is empty */
	uint32_t     gen;            /* bumped whenever room appears: a byte taken, a reset */
	uint8_t      base[PTY_BUF];
} pty_ring_t;
#define NCCS      19


#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCGSID   0x5429
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TIOCGPTN   0x80045430
#define TIOCSPTLCK 0x40045431
#define TIOCGPTPEER 0x5441
#define TIOCPKT     0x5420
#define TIOCGPKT    0x80045438
#define TIOCPKT_DATA       0x00
#define TIOCPKT_FLUSHREAD  0x01
#define TIOCPKT_FLUSHWRITE 0x02   /* _IO('T', 0x41): open the peer, as Linux 4.13+ */
#define TIOCNOTTY  0x5422
#define TIOCOUTQ   0x5411
#define FIONREAD   0x541B   /* = TIOCINQ */
#define TCFLSH     0x540B
#define TCIFLUSH   0
#define TCOFLUSH   1
#define TCIOFLUSH  2

/* c_lflag */
#define TOSTOP     0x0100

/* c_iflag */
#define ICRNL   0x0100
#define INLCR   0x0040
#define IGNCR   0x0080
/* c_oflag */
#define OPOST   0x0001
#define ONLCR   0x0004
/* c_lflag */
#define ISIG    0x0001
#define ICANON  0x0002
#define ECHO    0x0008
#define ECHOE   0x0010
#define ECHOK   0x0020
/* c_cc */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VSUSP   10

typedef struct {
	pty_ring_t   m2s, s2m;   /* master→slave, slave→master */
	int          in_use, master_open;
	int          slave_open;   /* open slave files: the hangup is the last one's close */
	int          index;
	spinlock_t   lock;
	struct poll_src master;  /* who waits on the master: readers for s2m's data, writers for room in m2s, pollers */
	struct poll_src slave;   /* and on the slaves: the other way round */
	uint8_t      m2s_blocked; /* a master writer or poller found m2s full: the slave's next read wakes it */

	uint32_t     c_iflag, c_oflag, c_cflag, c_lflag;
	uint8_t      c_line;
	uint8_t      c_cc[NCCS];

	uint8_t      line[PTY_BUF];   /* pending canonical line (not yet committed) */
	uint32_t     line_len;
	int          eof;             /* ^D with an empty line → a 0-byte read (EOF) */

	uint16_t     win[4];     /* rows, cols, xpix, ypix */
	pid_t        fg_pgrp;    /* foreground process group (job control) */
	uint32_t     ispeed, ospeed;   /* termios2's, kept for a BOTHER speed */
	uid_t        owner;      /* who opened the master: only they (or root) open the slave */
	int          pkt;        /* TIOCPKT: master reads start with a control byte */
	uint8_t      pkt_ctrl;   /* TIOCPKT_* status not yet read by the master */
	tty_line_t   sline, mline;   /* the slave's and the master's line discipline */
	const void *instance;    /* the devpts its master was opened in (devfs.c), NULL: the machine's */
} pty_t;

static pty_t     *ptys[PTY_LIMIT];     /* made on first use, kept (see PTY_LIMIT) */
static void      *pts_nodes[PTY_LIMIT]; /* the /dev/pts/N entry of each, shown while in use */
static int        pty_max = PTY_LIMIT;  /* /proc/sys/kernel/pty/max */
static int        pty_nr;               /* /proc/sys/kernel/pty/nr: pairs in use */
static spinlock_t pool_lock = SPINLOCK_INIT;
static mutex_t    ptmx_mutex = MUTEX_INIT;   /* one ptmx open at a time makes a new pair */

/* /dev/pts/N's number as Linux encodes it: minor N of major 136, the minor's high
 * bits above the major (new_encode_dev), so pts/300 is 136:300 */
static dev_t pts_rdev(int i)
{
	return (dev_t)(((uint32_t)i & 0xff) | (PTS_MAJOR << 8) | (((uint32_t)i & ~0xffu) << 12));
}
static int pts_index(dev_t r)
{
	if ((((uint32_t)r & 0xfff00) >> 8) != PTS_MAJOR) return -1;
	int i = (int)(((uint32_t)r & 0xff) | (((uint32_t)r >> 12) & 0xfff00));
	return i < PTY_LIMIT ? i : -1;
}
static pty_t *pty_at(int i)
{
	return i < 0 || i >= PTY_LIMIT ? NULL : __atomic_load_n(&ptys[i], __ATOMIC_ACQUIRE);
}

int pty_sysctl_max(void) { return pty_max; }
int pty_sysctl_nr(void) { return __atomic_load_n(&pty_nr, __ATOMIC_RELAXED); }
/* 0..PTY_LIMIT; pairs already open beyond a lowered max stay open, as on Linux */
int pty_sysctl_set_max(int v)
{
	if (v < 0 || v > PTY_LIMIT) return -EINVAL;
	__atomic_store_n(&pty_max, v, __ATOMIC_RELAXED);
	return 0;
}
static vfs_fops_t pts_fops;

static uint32_t r_avail(const pty_ring_t *r) { return (r->h + r->size - r->t) % r->size; }
static uint32_t r_free(const pty_ring_t *r)  { return r->size - 1 - r_avail(r); }
/* room a writer may count on: what fits once the ring has grown all the way */
static uint32_t r_room(const pty_ring_t *r)  { return PTY_PENDING_MAX - r_avail(r); }

static void ring_put(pty_ring_t *r, uint8_t c)
{
	if (r_free(r) == 0) return;
	r->buf[r->h] = c; r->h = (r->h + 1) % r->size;
}

static uint8_t ring_get(pty_ring_t *r)
{
	uint8_t c = r->buf[r->t];
	r->t = (r->t + 1) % r->size;
	r->gen++;
	return c;
}

/* (Re)start r empty in its base; the heap buffer it had, for the caller to
 * free once p->lock is dropped (NULL: none). */
static void *ring_reset(pty_ring_t *r)
{
	void *old = r->buf != r->base ? r->buf : NULL;
	r->buf = r->base;
	r->size = PTY_BUF;
	r->h = r->t = 0;
	r->gen++;
	return old;
}

/* under p->lock: once a grown ring is read empty it goes back to its base */
static void *ring_drained(pty_ring_t *r)
{
	return r->buf != r->base && r->h == r->t ? ring_reset(r) : NULL;
}

/* Make r hold `want` more bytes than wait in it now, up to PTY_PENDING_MAX
 * in all. The buffer is allocated with p->lock dropped; if the ring changed
 * meanwhile so that the new one is no longer needed, it is dropped instead.
 * 0 when memory ran out (the writer then waits for a reader, as before). */
static int ring_grow(pty_t *p, pty_ring_t *r, uint32_t want)
{
	uint64_t f = spin_lock_irq(&p->lock);
	uint32_t need = r_avail(r) + want + 1, size = r->size;
	spin_unlock_irq(&p->lock, f);
	if (need <= size || size > PTY_PENDING_MAX) return 1;
	uint32_t ns = size * 2 > need ? size * 2 : need;
	if (ns > PTY_PENDING_MAX + 1) ns = PTY_PENDING_MAX + 1;
	uint8_t *nb = kmalloc(ns), *old = NULL;
	if (!nb) return 0;
	f = spin_lock_irq(&p->lock);
	if (r->size < ns && r_avail(r) < ns) {
		uint32_t n = 0;
		while (r->h != r->t) nb[n++] = ring_get(r);
		old = r->buf != r->base ? r->buf : NULL;
		r->buf = nb;
		r->size = ns;
		r->t = 0;
		r->h = n;
		nb = NULL;
	}
	spin_unlock_irq(&p->lock, f);
	kfree(nb);
	kfree(old);
	return 1;
}

/* Read from ring r; block on `wq` until data, EOF when `peer_open`==0,
 * or interrupt on a pending signal (EINTR). */
static ssize_t ring_read(pty_t *p, pty_ring_t *r, wait_queue_t *wq, int *peer_open,
                         void *dst, size_t len, int nb)
{
	uint8_t *out = dst;
	size_t got = 0;
	while (got < len) {
		uint64_t f = spin_lock_irq(&p->lock);
		uint32_t avail = r_avail(r);
		if (avail == 0) {
			if (!*peer_open) { spin_unlock_irq(&p->lock, f); break; }   /* EOF */
			if (nb) { spin_unlock_irq(&p->lock, f); return got ? (ssize_t)got : -11; }
			sleep_on_locked(wq, &p->lock, f);
			if (task_has_actionable_signal()) return got ? (ssize_t)got : -4;
			continue;
		}
		uint32_t n = avail < (len - got) ? avail : (len - got);
		for (uint32_t i = 0; i < n; i++) out[got++] = ring_get(r);
		void *old = ring_drained(r);
		spin_unlock_irq(&p->lock, f);
		kfree(old);
		break;   /* return what we have (tty semantics: don't wait for full len) */
	}
	return (ssize_t)got;
}

/* Read from the slave end: an N_TTY-cooked m2s stream. In canonical mode a read
 * returns at most one line and blocks until a line (or EOF/signal) is ready. */
static ssize_t slave_cooked_read(pty_t *p, void *dst, size_t len, int nb)
{
	if (!(p->c_lflag & ICANON))
		return ring_read(p, &p->m2s, &p->slave, &p->master_open, dst, len, nb);

	uint8_t *out = dst;
	size_t got = 0;
	while (got < len) {
		uint64_t f = spin_lock_irq(&p->lock);
		uint32_t avail = r_avail(&p->m2s);
		if (avail == 0) {
			if (p->eof) { p->eof = 0; spin_unlock_irq(&p->lock, f); break; }
			if (!p->master_open) { spin_unlock_irq(&p->lock, f); break; }
			if (nb) { spin_unlock_irq(&p->lock, f); return got ? (ssize_t)got : -11; }
			sleep_on_locked(&p->slave, &p->lock, f);
			if (task_has_actionable_signal()) return got ? (ssize_t)got : -4;
			continue;
		}
		uint8_t c = ring_get(&p->m2s);
		out[got++] = c;
		void *old = ring_drained(&p->m2s);
		spin_unlock_irq(&p->lock, f);
		kfree(old);
		if (c == '\n') break;   /* one line per canonical read */
	}
	return (ssize_t)got;
}

/* echo a byte back toward the master (slave→master ring) */
static void echo_byte(pty_t *p, uint8_t c)
{
	if (c == '\n') ring_put(&p->s2m, '\r');
	ring_put(&p->s2m, c);
}

static void echo_erase(pty_t *p)
{
	ring_put(&p->s2m, '\b');
	ring_put(&p->s2m, ' ');
	ring_put(&p->s2m, '\b');
}

/* Master write: feed bytes through the line discipline into the slave's m2s
 * stream. Returns the bytes taken: it stops before a byte that needs room m2s
 * does not have (a raw byte, a canonical line's commit), as Linux's master
 * write waits for the slave's tty buffers (test_ptym2s). With no slave open
 * nobody can make room, and such bytes are dropped instead. */
static ssize_t ldisc_input(pty_t *p, const void *src, size_t len)
{
	const uint8_t *in = src;
	int wake_slave = 0, wake_master = 0;
	uint64_t f = spin_lock_irq(&p->lock);
	size_t i;

	for (i = 0; i < len; i++) {
		uint8_t c = in[i];

		if (c == '\r') {
			if (p->c_iflag & IGNCR) continue;
			if (p->c_iflag & ICRNL) c = '\n';
		} else if (c == '\n' && (p->c_iflag & INLCR)) {
			c = '\r';
		}

		uint32_t need = !(p->c_lflag & ICANON) ? 1 :
		                c == '\n' ? p->line_len + 1 :
		                c == p->c_cc[VEOF] ? p->line_len : 0;
		if (need && r_free(&p->m2s) < need && p->slave_open) break;

		if (p->c_lflag & ISIG) {
			int sig = 0;
			if (c == p->c_cc[VINTR])      sig = SIGINT;
			else if (c == p->c_cc[VQUIT]) sig = SIGQUIT;
			else if (c == p->c_cc[VSUSP]) sig = SIGTSTP;
			if (sig) {
				pid_t pg = p->fg_pgrp;
				spin_unlock_irq(&p->lock, f);
				if (pg > 0) task_signal_pgrp(pg, sig);
				f = spin_lock_irq(&p->lock);
				continue;
			}
		}

		if (!(p->c_lflag & ICANON)) {
			ring_put(&p->m2s, c); wake_slave = 1;
			if (p->c_lflag & ECHO) { echo_byte(p, c); wake_master = 1; }
			continue;
		}

		if (c == p->c_cc[VERASE] || c == 0x7F || c == '\b') {
			if (p->line_len > 0) {
				p->line_len--;
				if (p->c_lflag & ECHO) { echo_erase(p); wake_master = 1; }
			}
			continue;
		}
		if (c == p->c_cc[VKILL]) {
			while (p->line_len > 0) {
				p->line_len--;
				if (p->c_lflag & ECHO) { echo_erase(p); wake_master = 1; }
			}
			continue;
		}
		if (c == p->c_cc[VEOF]) {
			if (p->line_len == 0) { p->eof = 1; wake_slave = 1; }
			else {
				for (uint32_t j = 0; j < p->line_len; j++)
					ring_put(&p->m2s, p->line[j]);
				p->line_len = 0; wake_slave = 1;
			}
			continue;
		}
		if (c == '\n') {
			if (p->c_lflag & ECHO) { echo_byte(p, '\n'); wake_master = 1; }
			for (uint32_t j = 0; j < p->line_len; j++)
				ring_put(&p->m2s, p->line[j]);
			ring_put(&p->m2s, '\n');
			p->line_len = 0; wake_slave = 1;
			continue;
		}
		if (p->line_len < sizeof(p->line)) {
			p->line[p->line_len++] = c;
			if (p->c_lflag & ECHO) { echo_byte(p, c); wake_master = 1; }
		}
	}

	spin_unlock_irq(&p->lock, f);
	if (wake_slave)  poll_src_wake(&p->slave, POLLIN_SET);
	if (wake_master) poll_src_wake(&p->master, POLLIN_SET);
	return (ssize_t)i;
}

/* Slave write: OPOST/ONLCR cook on the way back to the master. A full ring
 * makes the writer wait for the master to read, as a tty write does; it must
 * not drop bytes, and it must not return 0 for a write of more than 0. With
 * O_NONBLOCK and nothing taken: EAGAIN. Master gone: EIO. A newline under
 * ONLCR waits until "\r\n" fits, so the pair is never split by a full ring. */
static ssize_t ldisc_output(pty_t *p, const void *src, size_t len, int nb)
{
	const uint8_t *in = src;
	size_t done = 0;
	int no_mem = 0;
	while (done < len) {
		uint64_t f = spin_lock_irq(&p->lock);
		if (!p->master_open) {
			spin_unlock_irq(&p->lock, f);
			return done ? (ssize_t)done : -5;
		}
		int crlf = (p->c_oflag & OPOST) && (p->c_oflag & ONLCR);
		size_t start = done;
		while (done < len) {
			uint32_t fr = r_free(&p->s2m);
			uint8_t c = in[done];
			if (crlf && c == '\n') {
				if (fr < 2) break;
				ring_put(&p->s2m, '\r');
			} else if (fr < 1) {
				break;
			}
			ring_put(&p->s2m, c);
			done++;
		}
		if (done > start || done == len) {
			spin_unlock_irq(&p->lock, f);
			poll_src_wake(&p->master, POLLIN_SET);
			continue;
		}
		/* full, but not yet as far as Linux lets output wait: grow */
		/* each byte may become two (CR LF), so ask room for both */
		uint32_t want = (uint32_t)(len - done) * (crlf ? 2 : 1), room = r_room(&p->s2m);
		if (!no_mem && (room >= 2 || (room >= 1 && !(crlf && in[done] == '\n')))) {
			spin_unlock_irq(&p->lock, f);
			no_mem = !ring_grow(p, &p->s2m, want < room ? want : room);
			continue;
		}
		if (nb) {
			spin_unlock_irq(&p->lock, f);
			return done ? (ssize_t)done : -11;
		}
		sleep_on_locked(&p->slave, &p->lock, f);   /* master_read wakes us */
		if (task_has_actionable_signal())
			return done ? (ssize_t)done : -4;
	}
	return (ssize_t)done;
}

/* ── a line discipline on one end ────────────────────────────── */

/* What the slave's discipline sends: for the master's reader, or for the
 * discipline there. As much as output may wait (PTY_PENDING_MAX); the master's
 * next read tells it there is room again. */
static int sline_write(void *tty, const uint8_t *b, int n)
{
	pty_t *p = tty;
	if (n <= 0) return 0;
	if (tty_line_receive(&p->mline, b, (size_t)n)) return n;
	if (!p->master_open) return -EIO;
	ring_grow(p, &p->s2m, (uint32_t)n);
	uint64_t f = spin_lock_irq(&p->lock);
	int done = 0;
	while (done < n && r_free(&p->s2m)) ring_put(&p->s2m, b[done++]);
	spin_unlock_irq(&p->lock, f);
	if (done) poll_src_wake(&p->master, POLLIN_SET);
	return done;
}

/* What the master's discipline sends: typed at the slave, so its N_TTY takes
 * it (a program that wants the bytes sets raw mode), or its discipline. */
static int mline_write(void *tty, const uint8_t *b, int n)
{
	pty_t *p = tty;
	if (n <= 0) return 0;
	if (tty_line_receive(&p->sline, b, (size_t)n)) return n;
	ring_grow(p, &p->m2s, (uint32_t)n + ((p->c_lflag & ICANON) ? p->line_len + 1 : 0));
	int done = (int)ldisc_input(p, b, (size_t)n);
	if (done < n) p->m2s_blocked = 1;
	return done;
}

/* What one end has not read yet goes, and writers waiting for room hear of it */
static void unread_drop(pty_t *p, int master)
{
	uint64_t f = spin_lock_irq(&p->lock);
	void *old = ring_reset(master ? &p->s2m : &p->m2s);
	if (!master) {
		p->line_len = 0;
		p->eof = 0;
	}
	spin_unlock_irq(&p->lock, f);
	kfree(old);
	poll_src_wake(master ? &p->slave : &p->master, POLLOUT_SET);
}

static void sline_changed(void *tty, int num)
{
	pty_t *p = tty;
	p->c_line = (uint8_t)num;
	unread_drop(p, 0);
}

/* the master's own termios is nobody's to read */
static void mline_changed(void *tty, int num) { (void)num; unread_drop(tty, 1); }

static const tty_line_ops_t sline_ops = { .write = sline_write, .changed = sline_changed };
static const tty_line_ops_t mline_ops = { .write = mline_write, .changed = mline_changed };

/* A write to the end whose peer carries a discipline: all of it goes there at
 * once, never waiting. cook: the slave's output processing first (ONLCR). */
static ssize_t line_feed(tty_line_t *to, const uint8_t *kb, size_t n, int cook)
{
	uint8_t out[128];
	size_t m = 0;
	if (!cook) { tty_line_receive(to, kb, n); return (ssize_t)n; }
	for (size_t i = 0; i < n; i++) {
		if (m + 2 > sizeof out) { tty_line_receive(to, out, m); m = 0; }
		if (kb[i] == '\n') out[m++] = '\r';
		out[m++] = kb[i];
	}
	tty_line_receive(to, out, m);
	return (ssize_t)n;
}

static void termios_pack(pty_t *p, uint8_t t[36])
{
	memset(t, 0, 36);
	((uint32_t *)t)[0] = p->c_iflag;
	((uint32_t *)t)[1] = p->c_oflag;
	((uint32_t *)t)[2] = p->c_cflag;
	((uint32_t *)t)[3] = p->c_lflag;
	t[16] = p->c_line;
	memcpy(t + 17, p->c_cc, NCCS);
}

static void termios_unpack(pty_t *p, const uint8_t t[36])
{
	p->c_iflag = ((const uint32_t *)t)[0];
	p->c_oflag = ((const uint32_t *)t)[1];
	p->c_cflag = ((const uint32_t *)t)[2];
	p->c_lflag = ((const uint32_t *)t)[3];
	p->c_line  = t[16];
	memcpy(p->c_cc, t + 17, NCCS);
}

/* What waits on this end, as Linux's n_tty answers TIOCINQ: the slave's
 * committed input (a canonical line once its newline is in; m2s holds nothing
 * else, the line being edited is apart), the master's the slave's output. */
static int pty_inq(pty_t *p, int master)
{
	uint64_t f = spin_lock_irq(&p->lock);
	int n = (int)r_avail(master ? &p->s2m : &p->m2s);
	spin_unlock_irq(&p->lock, f);
	return n;
}

/* TCFLSH: TCIFLUSH drops this end's input (the slave's line being edited and
 * its EOF too). A write lands in the peer's input at once, where Linux's
 * TCOFLUSH no longer reaches it either: nothing to drop on the output side. */
static int pty_flush(pty_t *p, int master, uint64_t arg)
{
	if (arg != TCIFLUSH && arg != TCOFLUSH && arg != TCIOFLUSH) return -EINVAL;
	/* a packet-mode master hears of the slave's flushes, as Linux names them:
	 * the terminal's read queue (FLUSHREAD), its write queue (FLUSHWRITE) */
	if (!master && p->pkt) {
		uint64_t pf = spin_lock_irq(&p->lock);
		if (arg != TCOFLUSH) p->pkt_ctrl |= TIOCPKT_FLUSHREAD;
		if (arg != TCIFLUSH) p->pkt_ctrl |= TIOCPKT_FLUSHWRITE;
		spin_unlock_irq(&p->lock, pf);
		poll_src_wake(&p->master, POLLIN_SET | POLLPRI);
	}
	if (arg != TCOFLUSH) unread_drop(p, master);
	return 0;
}

static int pty_common_ioctl(pty_t *p, int master, uint32_t cmd, uint64_t arg)
{
	int lr;
	if (tty_line_ioctl(master ? &p->mline : &p->sline, cmd, arg, &lr)) return lr;
	switch (cmd) {
	case FIONREAD: {
		int n = pty_inq(p, master);
		return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
	}
	case TIOCOUTQ: {   /* nothing is held between the ends (Linux pty: 0) */
		int n = 0;
		return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
	}
	case TCFLSH:
		return pty_flush(p, master, arg);
	case TCGETS: {
		uint8_t t[36];
		termios_pack(p, t);
		return termios_to_user((void *)(uintptr_t)arg, t, 0);
	}
	case TCGETA: {   /* the old struct termio (LTP ioctl01: ENOTTY) */
		uint8_t t[36];
		termios_pack(p, t);
		return termio_to_user((void *)(uintptr_t)arg, t);
	}
	case TCSETA: case TCSETAW: case TCSETAF: {
		uint8_t t[36];
		termios_pack(p, t);
		if (termio_from_user(t, (const void *)(uintptr_t)arg)) return -EFAULT;
		uint64_t f = spin_lock_irq(&p->lock);
		termios_unpack(p, t);
		spin_unlock_irq(&p->lock, f);
		return 0;
	}
	case TCSETS: case TCSETSW: case TCSETSF: {
		uint8_t t[36];
		if (termios_from_user(t, (const void *)(uintptr_t)arg, 0)) return -EFAULT;
		uint64_t f = spin_lock_irq(&p->lock);
		termios_unpack(p, t);
		spin_unlock_irq(&p->lock, f);
		return 0;
	}
	/* termios2: the speeds after the termios. A pty keeps what it is given, a
	 * BOTHER speed too, as Linux; otherwise they follow CBAUD. glibc 2.42
	 * does tcgetattr/tcsetattr through these. */
	case TCGETS2: {
		uint8_t t[TERMIOS2_K_SIZE];
		termios_pack(p, t);
		uint32_t sp = termios_cbaud_speed(p->c_cflag);
		uint32_t sp2[2] = { sp ? sp : p->ispeed, sp ? sp : p->ospeed };
		memcpy(t + TERMIOS_K_SIZE, sp2, sizeof sp2);
		return termios_to_user((void *)(uintptr_t)arg, t, 1);
	}
	case TCSETS2: case TCSETSW2: case TCSETSF2: {
		uint8_t t[TERMIOS2_K_SIZE];
		if (termios_from_user(t, (const void *)(uintptr_t)arg, 1)) return -EFAULT;
		uint32_t sp2[2];
		memcpy(sp2, t + TERMIOS_K_SIZE, sizeof sp2);
		uint64_t f = spin_lock_irq(&p->lock);
		termios_unpack(p, t);
		p->ispeed = sp2[0];
		p->ospeed = sp2[1];
		spin_unlock_irq(&p->lock, f);
		return 0;
	}
	case TIOCGWINSZ:
		return copy_to_user((void *)(uintptr_t)arg, p->win, sizeof(p->win)) ? -14 : 0;
	case TIOCSWINSZ:
		return copy_from_user(p->win, (const void *)(uintptr_t)arg, sizeof(p->win)) ? -14 : 0;
	case TIOCSCTTY: {
		/* Acquiring the controlling terminal makes the caller's process group
		 * the foreground group, so an interactive shell's tcgetpgrp() matches
		 * its own pgrp and it skips the SIGTTIN job-control wait. */
		process_t *cur = task_current();
		int r = tty_acquire(p, pts_fops_ptr(), arg == 1);
		if (r < 0) return r;
		if (r == 0 && cur->pgrp > 0) p->fg_pgrp = cur->pgrp;
		return 0;
	}
	case TIOCGPGRP:
	{
		pid_t pgrp = pid_to_user(p->fg_pgrp);
		return copy_to_user((void *)(uintptr_t)arg, &pgrp, sizeof(pgrp)) ? -14 : 0;
	}
	case TIOCGSID: {   /* tcgetsid: the session it controls; ENOTTY unless it is the caller's */
		process_t *cur = task_current();
		if (!cur || cur->ctty != p) return -ENOTTY;
		pid_t sid = pid_to_user(cur->sid);
		return copy_to_user((void *)(uintptr_t)arg, &sid, sizeof(sid)) ? -14 : 0;
	}
	case TIOCSPGRP: {
		pid_t pgrp;
		if (copy_from_user(&pgrp, (const void *)(uintptr_t)arg, sizeof(pgrp))) return -EFAULT;
		pid_t fg;
		long r = tty_check_fg(p, 1, pgrp, &fg);
		if (r == 0) p->fg_pgrp = fg;
		return (int)r;
	}
	case TIOCNOTTY: {
		process_t *cur = task_current();
		if (cur && cur->ctty == p) { cur->ctty = NULL; cur->ctty_fops = NULL; }
		return 0;
	}
	}
	/* line-control requests have nothing to act on here; anything else must not
	 * read as success, or a caller trusts the buffer it passed */
	if (cmd == 0x540A && arg > 3) return -EINVAL;   /* TCXONC: TCOOFF..TCION only */
	switch (cmd) {
	case 0x5409: case 0x540A:                /* TCSBRK, TCXONC */
	case 0x540C: case 0x540D:                /* TIOCEXCL, TIOCNXCL */
	case 0x5425: case 0x5427: case 0x5428:   /* TCSBRKP, TIOCSBRK, TIOCCBRK */
		return 0;
	}
	return -ENOTTY;
}

/* ── master (/dev/ptmx) ──────────────────────────────────────── */

/* A new pair's state as Linux's: cooked, echoing, 24x80, owned by the opener.
 * A reused pair's grown rings go back to their base; drop[] gets their heap
 * buffers, freed by the caller outside its locks. */
static void pty_reset(pty_t *p, int index, void *drop[2])
{
	p->in_use = 1; p->master_open = 1; p->slave_open = 0;
	drop[0] = ring_reset(&p->m2s);
	drop[1] = ring_reset(&p->s2m);
	p->index = index;
	p->fg_pgrp = 0;
	p->pkt = 0;          /* a reused pair starts out of packet mode */
	p->pkt_ctrl = 0;
	p->owner = task_current() ? task_current()->euid : 0;
	p->line_len = 0; p->eof = 0;
	p->c_iflag = ICRNL;
	p->c_oflag = OPOST | ONLCR;
	p->c_cflag = 0x04BF;
	p->ispeed = p->ospeed = 38400;   /* B38400's */
	p->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;
	p->c_line  = 0;
	static const uint8_t def_cc[NCCS] = {
		0x03, 0x1C, 0x7F, 0x15, 0x04, 0x00, 0x01, 0x00, 0x11, 0x13,
		0x1A, 0x00, 0x12, 0x0F, 0x17, 0x16, 0x00, 0x00, 0x00 };
	memcpy(p->c_cc, def_cc, NCCS);
	p->win[0] = 24; p->win[1] = 80; p->win[2] = p->win[3] = 0;
	tty_line_revive(&p->sline);
	tty_line_revive(&p->mline);
}

/* Called under pool_lock: the pair is free again, and its node goes from /dev/pts. */
static void pty_release_locked(pty_t *p)
{
	p->in_use = 0;
	pty_nr--;
	if (pts_nodes[p->index]) devfs_node_set_hidden(pts_nodes[p->index], 1);
}

/* The lowest free number, as Linux's devpts gives it; a number never used before
 * gets its pair and its /dev/pts node here, outside the spinlock. ENOSPC past
 * kernel.pty.max, as Linux. */
int pty_of_instance(dev_t rdev, const void *inst)
{
	int yes = 0;
	uint64_t f = spin_lock_irq(&pool_lock);
	for (int i = 0; i < PTY_LIMIT && !yes; i++) yes = ptys[i] && ptys[i]->in_use && pts_rdev(i) == rdev && ptys[i]->instance == inst;
	spin_unlock_irq(&pool_lock, f);
	return yes;
}

static int ptmx_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	(void)flags;
	mutex_lock(&ptmx_mutex);
	uint64_t f = spin_lock_irq(&pool_lock);
	int i, lim = pty_max;
	for (i = 0; i < lim; i++)
		if (!ptys[i] || !ptys[i]->in_use) break;
	if (i >= lim) {
		spin_unlock_irq(&pool_lock, f);
		mutex_unlock(&ptmx_mutex);
		return -ENOSPC;
	}
	pty_t *p = ptys[i];
	if (!p) {
		/* a number never used: only this open makes pairs (ptmx_mutex), so it
		 * is still free once the pair and its node exist */
		spin_unlock_irq(&pool_lock, f);
		p = kmalloc(sizeof(*p));
		if (!p) { mutex_unlock(&ptmx_mutex); return -ENOMEM; }
		memset(p, 0, sizeof(*p));
		poll_src_init(&p->master);
		poll_src_init(&p->slave);
		ring_reset(&p->m2s);
		ring_reset(&p->s2m);
		p->lock = (spinlock_t)SPINLOCK_INIT;
		tty_line_init(&p->sline, &sline_ops, p, &p->slave);
		tty_line_init(&p->mline, &mline_ops, p, &p->master);
		p->index = i;
		char *name = kmalloc(12);
		void *node = NULL;
		if (name) {
			int n = 0;
			char d[8];
			int v = i, k = 0;
			do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
			name[n++] = 'p'; name[n++] = 't'; name[n++] = 's'; name[n++] = '/';
			while (k) name[n++] = d[--k];
			name[n] = '\0';
			/* 0666: pts_open lets only the master's owner (and root) in */
			node = devfs_node_add(name, S_IFCHR | 0666, pts_rdev(i), &pts_fops);
		}
		if (!node) {
			kfree(name);
			kfree(p);
			mutex_unlock(&ptmx_mutex);
			return -ENOMEM;
		}
		f = spin_lock_irq(&pool_lock);
		pts_nodes[i] = node;
		__atomic_store_n(&ptys[i], p, __ATOMIC_RELEASE);
	}
	void *drop[2];
	pty_reset(p, i, drop);
	p->instance = inode ? inode->i_sb : NULL;
	pty_nr++;
	devfs_node_set_hidden(pts_nodes[i], 0);
	spin_unlock_irq(&pool_lock, f);
	mutex_unlock(&ptmx_mutex);
	kfree(drop[0]);
	kfree(drop[1]);
	file->priv = p;
	return 0;
}

/* The line discipline works under p->lock with interrupts off, where user memory
 * must not be touched, so it only ever sees a kernel copy. A pty read or write may
 * be short, so one bounce buffer per call will do. */
#define PTY_BOUNCE 4096UL

static ssize_t ldisc_from_user(pty_t *p, ssize_t (*ldisc)(pty_t *, const void *, size_t),
                               const void *buf, size_t len)
{
	if (!len) return 0;
	size_t n = len < PTY_BOUNCE ? len : PTY_BOUNCE;
	uint8_t *kb = kmalloc(n);
	if (!kb) return -ENOMEM;
	ssize_t r = fop_copy_from(kb, buf, n) ? -14 : ldisc(p, kb, n);
	kfree(kb);
	return r;
}

/* What is taken from the ring before a fault is lost, as for any read that faults. */
static ssize_t copy_read_out(void *buf, const uint8_t *kb, ssize_t r)
{
	if (r > 0 && fop_copy_to(buf, kb, (size_t)r) != 0) return -EFAULT;
	return r;
}

/* Packet mode (TIOCPKT), as Linux: a pending status (TIOCPKT_FLUSHREAD,
 * TIOCPKT_FLUSHWRITE) is read alone as one byte; otherwise the data comes
 * after a TIOCPKT_DATA byte. Terminal emulators built on VTE turn it on before
 * they start the shell, and stopped there when Ranix refused it (ENOTTY). */
static ssize_t master_read_pkt(vfs_file_t *file, pty_t *p, void *buf, size_t len)
{
	if (!len) return 0;
	uint64_t f = spin_lock_irq(&p->lock);
	uint8_t ctrl = p->pkt_ctrl;
	p->pkt_ctrl = 0;
	spin_unlock_irq(&p->lock, f);
	if (ctrl) return fop_copy_to(buf, &ctrl, 1) ? -EFAULT : 1;
	size_t n = len - 1 < PTY_BOUNCE - 1 ? len - 1 : PTY_BOUNCE - 1;
	uint8_t *kb = kmalloc(n + 1);
	if (!kb) return -ENOMEM;
	kb[0] = TIOCPKT_DATA;
	ssize_t r = n ? ring_read(p, &p->s2m, &p->master, &p->slave_open, kb + 1, n,
	                          file->flags & O_NONBLOCK) : 0;
	if (r > 0) {
		if (fop_copy_to(buf, kb, (size_t)r + 1)) r = -EFAULT;
		else { poll_src_wake(&p->slave, POLLOUT_SET); tty_line_wakeup(&p->sline); r += 1; }
	} else if (r == 0 && n > 0 && !p->slave_open) {
		r = -EIO;
	}
	kfree(kb);
	return r;
}

static ssize_t master_read(vfs_file_t *file, void *buf, size_t len)
{
	pty_t *p = file->priv;
	ssize_t lr;
	if (tty_line_read(&p->mline, buf, len, &lr)) return lr;
	if (p->pkt) return master_read_pkt(file, p, buf, len);
	size_t n = len < PTY_BOUNCE ? len : PTY_BOUNCE;
	uint8_t *kb = kmalloc(n ? n : 1);
	if (!kb) return -ENOMEM;
	ssize_t r = copy_read_out(buf, kb, ring_read(p, &p->s2m, &p->master, &p->slave_open,
	                                             kb, n, file->flags & O_NONBLOCK));
	kfree(kb);
	/* drained, and no slave open: the terminal is gone, EIO as on Linux */
	if (r == 0 && n > 0 && !p->slave_open) return -EIO;
	if (r > 0) {
		poll_src_wake(&p->slave, POLLOUT_SET);
		tty_line_wakeup(&p->sline);
	}
	return r;
}
static ssize_t sline_feed(pty_t *p, const void *kb, size_t n) { return line_feed(&p->sline, kb, n, 0); }

/* A full m2s makes the writer wait for the slave to read, or EAGAIN with
 * O_NONBLOCK when nothing was taken; a blocking write goes on until all of it
 * is in, as Linux's tty write does. */
static ssize_t master_write(vfs_file_t *file, const void *buf, size_t len)
{
	pty_t *p = file->priv;
	int nb = file->flags & O_NONBLOCK;
	size_t done = 0;
	ssize_t lr;
	if (tty_line_write_file(&p->mline, buf, len, &lr)) return lr;
	while (done < len) {
		if (tty_line_taken(&p->sline)) {   /* the slave's discipline takes it as it is */
			ssize_t t = ldisc_from_user(p, sline_feed, (const uint8_t *)buf + done, len - done);
			if (t < 0) return done ? (ssize_t)done : t;
			done += (size_t)t;
			continue;
		}
		/* room for this input (and a canonical line it may finish) before the
		 * line discipline takes it under the lock, where nothing can grow */
		size_t left = len - done;
		uint32_t want = left < PTY_BOUNCE ? (uint32_t)left : (uint32_t)PTY_BOUNCE;
		ring_grow(p, &p->m2s, want + ((p->c_lflag & ICANON) ? p->line_len + 1 : 0));
		uint64_t f = spin_lock_irq(&p->lock);
		uint32_t gen = p->m2s.gen;
		spin_unlock_irq(&p->lock, f);
		ssize_t r = ldisc_from_user(p, ldisc_input, (const uint8_t *)buf + done, left);
		if (r < 0) return done ? (ssize_t)done : r;
		done += (size_t)r;
		if (r > 0) {
			if (done < len && task_has_actionable_signal()) break;
			continue;
		}
		if (nb) return done ? (ssize_t)done : -EAGAIN;
		f = spin_lock_irq(&p->lock);
		if (p->m2s.gen != gen || !p->slave_open) { spin_unlock_irq(&p->lock, f); continue; }
		p->m2s_blocked = 1;
		sleep_on_locked(&p->master, &p->lock, f);   /* slave_read wakes us */
		if (task_has_actionable_signal()) return done ? (ssize_t)done : -EINTR;
	}
	return (ssize_t)done;
}
/* TIOCGPTPEER: open this master's slave and return its descriptor, as Linux's
 * ptm_open_peer. The slave is the one beside the master's own ptmx: in the
 * devpts it came from (pts/ptmx), or pts/ beside a /dev/ptmx, so a chroot or a
 * container gets its own. Of the flags, the access mode, O_NOCTTY, O_NONBLOCK
 * and O_CLOEXEC count; Linux checks no others (5.15 measured), nor does this.
 * GNOME's and XFCE's terminals (VTE) open
 * their shell's terminal this way: unanswered, no terminal window ever got a
 * shell. */
static int master_open_peer(vfs_file_t *file, pty_t *p, uint64_t flags)
{
	flags &= (uint64_t)(3 | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	char path[256];
	size_t l = strlen(file->path);
	if (l < 5 || l >= sizeof(path) - 16 || strcmp(file->path + l - 4, "ptmx") != 0) return -EINVAL;
	memcpy(path, file->path, l - 4);
	size_t n = l - 4;
	int in_pts = n >= 4 && memcmp(path + n - 4, "pts/", 4) == 0;
	if (!in_pts) { memcpy(path + n, "pts/", 4); n += 4; }
	char num[12]; int k = 0; unsigned v = (unsigned)p->index;
	do { num[k++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (k) path[n++] = num[--k];
	path[n] = '\0';
	int fd = vfs_open(path, (int)flags, 0);
	return fd < 0 ? (fd == -1 ? -EIO : fd) : fd;
}

static int master_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	pty_t *p = file->priv;
	if (cmd == TIOCGPTN) {
		uint32_t n = (uint32_t)p->index;
		return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
	}
	if (cmd == TIOCSPTLCK) return 0;   /* we don't lock slaves */
	if (cmd == TIOCGPTPEER) return master_open_peer(file, p, arg);
	if (cmd == TIOCPKT) {
		int on;
		if (copy_from_user(&on, (const void *)(uintptr_t)arg, sizeof(on))) return -EFAULT;
		uint64_t f = spin_lock_irq(&p->lock);
		p->pkt = on != 0;
		p->pkt_ctrl = 0;
		spin_unlock_irq(&p->lock, f);
		return 0;
	}
	if (cmd == TIOCGPKT) {
		int on = p->pkt;
		return copy_to_user((void *)(uintptr_t)arg, &on, sizeof(on)) ? -EFAULT : 0;
	}
	return pty_common_ioctl(p, 1, cmd, arg);
}
/* Readable with output waiting; hung up (and readable: the read says EIO) with
 * no slave open. Writable while a slave is open and the slave's input has
 * room (sshd waits for POLLOUT before it hands keystrokes on); when it has
 * none, the slave's next read tells the poller. */
static int master_poll(vfs_file_t *file)
{
	pty_t *p = file->priv;
	int r = 0;
	if (tty_line_poll(&p->mline, &r)) return r | (p->slave_open ? 0 : POLLHUP);
	if (r_avail(&p->s2m) > 0) r |= POLLIN_SET;
	if (p->pkt && p->pkt_ctrl) r |= POLLIN_SET | POLLPRI;   /* a status to read: POLLPRI too, as Linux */
	if (!p->slave_open) return r | POLLIN_SET | POLLHUP;
	if (!r_room(&p->m2s)) {   /* said first and looked at again: the slave's next read tells of its room */
		__atomic_store_n(&p->m2s_blocked, 1, __ATOMIC_SEQ_CST);
		smp_mb();
	}
	if (r_room(&p->m2s) > 0) r |= POLLOUT_SET;
	return r;
}
static struct poll_src *master_poll_src(vfs_file_t *file) { return &((pty_t *)file->priv)->master; }
static int master_close(vfs_file_t *file)
{
	pty_t *p = file->priv;
	/* the disciplines go first, while the pair is certainly still this one's:
	 * the slave's loses the other side of its line, as Linux's hangup */
	tty_line_hangup(&p->mline);
	tty_line_hangup(&p->sline);
	/* Clear master_open under p->lock (the slave's EOF read + sleep use it),
	 * but decide slot reuse under pool_lock so it's atomic against a concurrent
	 * pts_open / ptmx_open. Order is always pool_lock -> p->lock. */
	uint64_t pf = spin_lock_irq(&pool_lock);
	uint64_t f  = spin_lock_irq(&p->lock);
	p->master_open = 0;
	pid_t fg = p->fg_pgrp;
	int both_closed = !p->slave_open;
	spin_unlock_irq(&p->lock, f);
	if (both_closed) pty_release_locked(p);
	spin_unlock_irq(&pool_lock, pf);
	/* Terminal hangup: SIGHUP+SIGCONT the foreground group and detach the ctty
	 * from every process that had this pty as its controlling terminal. The
	 * signal goes first: a reader woken before it saw EOF and went on, and the
	 * SIGHUP that came after found a process that had already moved on. */
	tty_hangup(p, fg);
	pty_test_gap();
	poll_src_gone(&p->slave);   /* its readers see EOF, its writers EIO */
	return 0;
}

/* ── slave (/dev/pts/N) ──────────────────────────────────────── */

static int pts_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	pty_t *p = pty_at(pts_index(inode->rdev));
	if (!p) return -ENXIO;
	/* Check in_use and mark the slave attached under pool_lock so a concurrent
	 * master_close + ptmx_open can't free and reuse the slot underneath us. */
	uint64_t pf = spin_lock_irq(&pool_lock);
	if (!p->in_use) { spin_unlock_irq(&pool_lock, pf); return -ENXIO; }
	/* Linux grantpt: the slave belongs to whoever opened the master. The node
	 * itself is 0666 so a non-root terminal (the desktop as its user) gets here;
	 * this is the gate, not the mode bits. */
	process_t *me = task_current();
	if (me && me->euid != p->owner && !capable_task(me, CAP_DAC_OVERRIDE)) { spin_unlock_irq(&pool_lock, pf); return -EACCES; }
	uint64_t f = spin_lock_irq(&p->lock);
	p->slave_open++;
	spin_unlock_irq(&p->lock, f);
	spin_unlock_irq(&pool_lock, pf);
	file->priv = p;
	/* a session leader with no terminal takes this one, as Linux's tty_open */
	if (!(flags & O_NOCTTY) && me && tty_acquire(p, pts_fops_ptr(), 0) == 0 && me->pgrp > 0)
		p->fg_pgrp = me->pgrp;
	return 0;
}
static ssize_t slave_read(vfs_file_t *file, void *buf, size_t len)
{
	pty_t *p = file->priv;
	for (;;) {
		int jc = tty_jobctl_check(p, &pts_fops, p->fg_pgrp, SIGTTIN);
		if (jc < 0) return jc;
		if (jc == 0) break;
	}
	ssize_t lr;
	if (tty_line_read(&p->sline, buf, len, &lr)) return lr;
	size_t n = len < PTY_BOUNCE ? len : PTY_BOUNCE;
	uint8_t *kb = kmalloc(n ? n : 1);
	if (!kb) return -ENOMEM;
	ssize_t r = copy_read_out(buf, kb, slave_cooked_read(p, kb, n, file->flags & O_NONBLOCK));
	kfree(kb);
	/* room again for a master writer or poller that found none */
	if (r > 0 && __atomic_exchange_n(&p->m2s_blocked, 0, __ATOMIC_ACQ_REL)) {
		poll_src_wake(&p->master, POLLOUT_SET);
		tty_line_wakeup(&p->mline);
	}
	return r;
}
static ssize_t slave_write(vfs_file_t *file, const void *buf, size_t len)
{
	pty_t *p = file->priv;
	if (p->c_lflag & TOSTOP) {
		for (;;) {
			int jc = tty_jobctl_check(p, &pts_fops, p->fg_pgrp, SIGTTOU);
			if (jc < 0) return jc;
			if (jc == 0) break;
		}
	}
	if (!len) return 0;
	ssize_t lr;
	if (tty_line_write_file(&p->sline, buf, len, &lr)) return lr;
	size_t n = len < PTY_BOUNCE ? len : PTY_BOUNCE;
	uint8_t *kb = kmalloc(n);
	if (!kb) return -ENOMEM;
	int cook = (p->c_oflag & OPOST) && (p->c_oflag & ONLCR);
	ssize_t r = fop_copy_from(kb, buf, n) ? -EFAULT :
	            tty_line_taken(&p->mline) ? line_feed(&p->mline, kb, n, cook) :
	            ldisc_output(p, kb, n, file->flags & O_NONBLOCK);
	kfree(kb);
	return r;
}
static int slave_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	if (cmd == 0x541D) return tty_tioccons(file);   /* TIOCCONS: kernel/tty/tty_core.c */
	return pty_common_ioctl(file->priv, 0, cmd, arg);
}
/* Readable once a full line (or EOF) is committed to m2s in canonical mode, any
 * byte otherwise; writable while there is room toward the master ("\r\n" needs
 * two); hung up once the master is gone. */
static int slave_poll(vfs_file_t *file)
{
	pty_t *p = file->priv;
	int r = 0;
	if (tty_line_poll(&p->sline, &r)) return r | (p->master_open ? 0 : POLLHUP);
	if (r_avail(&p->m2s) > 0 || ((p->c_lflag & ICANON) && p->eof))
		r |= POLLIN_SET;
	if (!p->master_open) r |= POLLIN_SET | POLLHUP;
	else if (r_room(&p->s2m) >= 2) r |= POLLOUT_SET;
	return r;
}
static struct poll_src *slave_poll_src(vfs_file_t *file) { return &((pty_t *)file->priv)->slave; }
static int slave_close(vfs_file_t *file)
{
	pty_t *p = file->priv;
	uint64_t pf = spin_lock_irq(&pool_lock);
	uint64_t f  = spin_lock_irq(&p->lock);
	/* sshd opens the slave once more by name and closes it after TIOCSCTTY;
	 * the shell still holds the first file, so that close is no hangup. A
	 * flag here gave the master EOF as soon as its buffer ran dry: dropbear
	 * closed the pty and a "sh -c" in the session never got to print. */
	if (p->slave_open > 0) p->slave_open--;
	int last = p->slave_open == 0;
	int both_closed = last && !p->master_open;
	spin_unlock_irq(&p->lock, f);
	if (both_closed) pty_release_locked(p);
	spin_unlock_irq(&pool_lock, pf);
	if (last) poll_src_gone(&p->master);   /* its readers see EOF, its writers stop waiting for a reader */
	return 0;
}

/* Test kernels only: PR_RANIX_TEST_HOOK bit 2 (kernel/mm/reclaim.c) holds a
 * master close for 200 ms between its two steps, so a reader woken before the
 * hangup has every chance to run (test_ptyhuprace). */
static void pty_test_gap(void)
{
	process_t *c = task_current();
	if (!c || !c->vm || !(c->vm->test_hook & 2)) return;
	uint64_t end = mono_ns() + 200000000ULL;
	while (mono_ns() < end) task_sleep_until_ns(end);
}

static vfs_fops_t ptmx_fops = {
	.takes_async = 1,
	.open = ptmx_open, .read = master_read, .write = master_write,
	.ioctl = master_ioctl, .poll = master_poll, .poll_src = master_poll_src, .close = master_close,
};
static void pts_ctty_info(void *tty, uint32_t *dev, pid_t *fg)
{
	pty_t *p = tty;
	*dev = (uint32_t)pts_rdev(p->index);
	*fg = p->fg_pgrp;
}

static vfs_fops_t pts_fops = {
	.takes_async = 1,
	.open = pts_open, .read = slave_read, .write = slave_write,
	.ioctl = slave_ioctl, .poll = slave_poll, .poll_src = slave_poll_src, .close = slave_close,
	.ctty_info = pts_ctty_info,
};

vfs_fops_t *pts_fops_ptr(void) { return &pts_fops; }

/* stat of /dev/pts/N, as devpts mounted gid=5,mode=620 (every distribution's):
 * the master's opener owns it, 0620 group tty. The node was 0666 root, which
 * grantpt's checks refuse (LTP pty01, ptem01). A free slot reads 0600 root. */
static void pts_attr(dev_t rdev, vfs_stat_t *out)
{
	pty_t *p = pty_at(pts_index(rdev));
	int used = p && p->in_use;
	out->mode = S_IFCHR | (used ? 0620 : 0600);
	out->uid  = used ? p->owner : 0;
	out->gid  = used ? 5 : 0;
}

void pty_init(void)
{
	devfs_register_device("ptmx", S_IFCHR | 0666, (5 << 8) | 2, &ptmx_fops);
	devfs_set_major_attr(PTS_MAJOR, pts_attr);   /* the pts/N nodes come with their pairs */
}
