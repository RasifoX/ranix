/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TTY_LDISC_H
#define KERNEL_TTY_LDISC_H

#include <uapi/types.h>
#include <kernel/poll.h>
#include <kernel/sync.h>

/* Line disciplines: what the bytes of a terminal line mean. Every line starts
 * with N_TTY, which its driver does itself (echo, lines, signal characters).
 * TIOCSETD puts another one on it (KISS, PPP, SLCAN): from then on the bytes
 * that come in go to that discipline, the bytes it sends go out untouched, and
 * read(), write() and poll() on the terminal are the discipline's.
 *
 * A driver (each end of a pty, a USB serial port, a UART) keeps a tty_line_t
 * for every line and gives it tty_line_ops_t. A discipline fills a tty_ldisc_t
 * and registers it once. Neither knows the other. */

#define N_TTY     0
#define N_SLIP    1
#define N_PPP     3
#define N_AX25    5
#define N_6PACK   7
#define N_SLCAN   17
#define N_NULL    27            /* takes everything and does nothing; always there */
#define TTY_LDISC_MAX 31        /* the numbers TIOCSETD may name: 0..30 */

typedef struct tty_line tty_line_t;

typedef struct tty_ldisc {
	int         num;            /* N_* */
	const char *name;           /* /proc/tty/ldiscs */
	int         termios;        /* TCGETS, TCSETS, TCFLSH and FIONREAD still work, as the
	                             * terminal's. 0: ENOTTY, or EINVAL when there is no ioctl. */
	/* TIOCSETD chose it: 0, or -errno and the line keeps what it had. It may
	 * sleep and may write; l->data is the discipline's own. */
	int  (*open)(tty_line_t *l);
	/* Another discipline was chosen, the line hung up, or nobody has it open
	 * any more. Nothing calls the discipline now. It may sleep. */
	void (*close)(tty_line_t *l);
	/* Bytes came in. It must not sleep (an interrupt may bring them) and
	 * must not count on writing back here: the driver may hold its lock. */
	void (*receive)(tty_line_t *l, const uint8_t *p, size_t n);
	/* A byte came broken or a break came (the program asked to be told: INPCK,
	 * BRKINT, PARMRK): what is being put together is no good. The same rules. */
	void (*damaged)(tty_line_t *l);
	/* The line has room again after a tty_line_write that took less than it
	 * was given. The same rules as receive, but it may write. */
	void (*wakeup)(tty_line_t *l);
	/* The terminal's file operations; NULL: EIO for the first two, nothing
	 * ready for poll. They must not sleep for long: TIOCSETD waits. */
	ssize_t (*read)(tty_line_t *l, void *buf, size_t n);
	ssize_t (*write)(tty_line_t *l, const void *buf, size_t n);
	int  (*poll)(tty_line_t *l);
	/* -ENOIOCTLCMD: not one of the discipline's, the terminal's own */
	int  (*ioctl)(tty_line_t *l, uint32_t cmd, uint64_t arg);
} tty_ldisc_t;

typedef struct tty_line_ops {
	/* Bytes on the wire as they are: how many the line took now (0: none,
	 * wakeup tells when there is room), or -EIO when nothing is behind it.
	 * It never sleeps. */
	int  (*write)(void *tty, const uint8_t *p, int n);
	/* The discipline is another one now: termios' c_line is num, and what
	 * N_TTY held unread is gone, as when Linux closes it. NULL: nothing to do. */
	void (*changed)(void *tty, int num);
} tty_line_ops_t;

struct tty_line {
	spinlock_t   lock;              /* the fields down to dead */
	const tty_ldisc_t *disc;        /* NULL: N_TTY */
	uint32_t     users;             /* calls inside the discipline now */
	uint8_t      changing;          /* no new calls: it is being replaced */
	uint8_t      dead;              /* hung up: no discipline until tty_line_revive */
	uint8_t      hanging;           /* a thread is to take the discipline off */
	tty_line_t  *hang_next;
	wait_queue_t idle;              /* TIOCSETD waiting for users to be 0 */
	mutex_t      set_lock;          /* one change at a time */
	void        *data;              /* the discipline's */
	const tty_line_ops_t *ops;
	void        *tty;               /* the driver's */
	struct poll_src *pollers;       /* who polls the terminal: its fops' poll_src */
};

/* ---- for a discipline ---- */
void tty_ldisc_register(const tty_ldisc_t *d);
static inline int tty_line_write(tty_line_t *l, const uint8_t *p, int n) { return l->ops->write(l->tty, p, n); }
/* What the discipline's poll says has changed: these events (POLL*) may be there now */
static inline void tty_line_ready(tty_line_t *l, uint32_t events) { poll_src_wake(l->pollers, events); }

/* ---- for a driver ---- */
void tty_line_init(tty_line_t *l, const tty_line_ops_t *ops, void *tty, struct poll_src *pollers);
/* A discipline other than N_TTY is on the line. The calls below do nothing and
 * say 0 when there is none, so this only saves work. */
static inline int tty_line_taken(const tty_line_t *l) { return __atomic_load_n(&l->disc, __ATOMIC_ACQUIRE) != 0; }
int  tty_line_receive(tty_line_t *l, const uint8_t *p, size_t n);   /* 1: the discipline's bytes */
void tty_line_damaged(tty_line_t *l);
void tty_line_wakeup(tty_line_t *l);                                 /* room to write again */
int  tty_line_read(tty_line_t *l, void *buf, size_t n, ssize_t *ret);
int  tty_line_write_file(tty_line_t *l, const void *buf, size_t n, ssize_t *ret);
int  tty_line_poll(tty_line_t *l, int *ret);
/* TIOCGETD, TIOCSETD and the discipline's own ioctls: 1 when cmd was one of
 * them, its result in *ret. Called before the driver's own. */
int  tty_line_ioctl(tty_line_t *l, uint32_t cmd, uint64_t arg, int *ret);
void tty_line_release(tty_line_t *l);   /* the last file closed: N_TTY again */
void tty_line_hangup(tty_line_t *l);    /* the other side is gone: N_TTY, and TIOCSETD says EIO */
/* The same from where nothing may sleep (an interrupt, a lock held): a thread
 * takes the discipline off. again: the line itself goes on, for new opens. */
void tty_line_hangup_soon(tty_line_t *l, int again);
void tty_line_revive(tty_line_t *l);    /* a new line in the same place */

int  tty_ldiscs_list(char *buf, int size);      /* /proc/tty/ldiscs; its length */

#endif
