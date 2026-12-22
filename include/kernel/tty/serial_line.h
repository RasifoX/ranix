/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TTY_SERIAL_LINE_H
#define KERNEL_TTY_SERIAL_LINE_H

#include <uapi/types.h>
#include <kernel/sync.h>
#include <kernel/vfs.h>
#include <kernel/tty/ldisc.h>

/* The terminal half of a serial port, whatever the wire: the line discipline
 * (input flags, signal characters, canonical editing, echo), the buffer readers
 * take from, termios, the window size and the controlling terminal. Every
 * serial port has one: the machine's UARTs (kernel/tty/serial_core.c) and the
 * USB adapters (drivers/usb/usb_serial.c). The driver brings bytes in
 * (sl_input) and takes the echo out (sl_echo_take).
 *
 * That is N_TTY. TIOCSETD puts another line discipline on the port (ldisc.h: KISS
 * for a packet radio modem, PPP): the driver then hands tty_line_receive the
 * bytes instead, and read, write, poll and ioctl are the discipline's. */

#define SL_RXBUF   8192
#define SL_LINE    4096         /* a canonical line held until it ends */
#define SL_ECHOBUF 512
#define SL_NCCS    19

/* termios bits a port acts on; the rest are cleared, so TCGETS shows what it does */
#define SL_IGNBRK  0x0001
#define SL_BRKINT  0x0002
#define SL_IGNPAR  0x0004
#define SL_PARMRK  0x0008
#define SL_INPCK   0x0010
#define SL_ISTRIP  0x0020
#define SL_INLCR   0x0040
#define SL_IGNCR   0x0080
#define SL_ICRNL   0x0100
#define SL_IXON    0x0400
#define SL_IXANY   0x0800
#define SL_IXOFF   0x1000
#define SL_IUTF8   0x4000
#define SL_IFLAGS  (SL_IGNBRK | SL_BRKINT | SL_IGNPAR | SL_PARMRK | SL_INPCK | SL_ISTRIP | SL_INLCR | \
                    SL_IGNCR | SL_ICRNL | SL_IXON | SL_IXANY | SL_IXOFF | SL_IUTF8)
#define SL_OPOST   0x0001
#define SL_ONLCR   0x0004
#define SL_OFLAGS  (SL_OPOST | SL_ONLCR)
#define SL_ISIG    0x0001
#define SL_ICANON  0x0002
#define SL_ECHO    0x0008
#define SL_ECHOE   0x0010
#define SL_ECHOK   0x0020
#define SL_ECHONL  0x0040
#define SL_NOFLSH  0x0080
#define SL_TOSTOP  0x0100
#define SL_ECHOCTL 0x0200
#define SL_ECHOKE  0x0800
#define SL_IEXTEN  0x8000
#define SL_LFLAGS  (SL_ISIG | SL_ICANON | SL_ECHO | SL_ECHOE | SL_ECHOK | SL_ECHONL | SL_NOFLSH | \
                    SL_TOSTOP | SL_ECHOCTL | SL_ECHOKE | SL_IEXTEN)
#define SL_CREAD   0x00000080u
#define SL_HUPCL   0x00000400u
#define SL_CLOCAL  0x00000800u
#define SL_CIBAUD  0x100F0000u
#define SL_VINTR  0
#define SL_VQUIT  1
#define SL_VERASE 2
#define SL_VKILL  3
#define SL_VEOF   4
#define SL_VTIME  5
#define SL_VMIN   6
#define SL_VSTART 8
#define SL_VSTOP  9
#define SL_VSUSP  10
#define SL_VEOL   11
#define SL_VREPRINT 12
#define SL_VDISCARD 13
#define SL_VWERASE 14
#define SL_VLNEXT 15
#define SL_VEOL2  16

typedef struct serial_line {
	spinlock_t   lock;          /* everything below */
	wait_queue_t rxq;           /* the port's head (kernel/poll.h): readers, pollers, writers that ^S holds */
	uint32_t     rh, rt;
	uint8_t      rx[SL_RXBUF];
	uint8_t      ends[SL_RXBUF / 8];   /* canonical: the byte ends a line */
	uint8_t      eofs[SL_RXBUF / 8];   /* it is no byte but a ^D: the read there returns 0 */
	uint32_t     iflag, oflag, cflag, lflag, ispeed, ospeed;
	uint8_t      line, cc[SL_NCCS];
	uint16_t     win[4];
	uint8_t      lbuf[SL_LINE]; /* canonical: the line being typed */
	uint32_t     llen;
	uint8_t      lnext;         /* ^V came: the next byte is no special one */
	uint8_t      stopped;       /* output held: SL_STOP_* */
	uint8_t      throttled;     /* IXOFF: the other end was told to stop */
	uint8_t      gone;          /* nothing behind it any more: reads end, writes are EIO */
	uint8_t      echo[SL_ECHOBUF];
	uint32_t     eh, et;
	pid_t        fg_pgrp;       /* foreground group, when a session's terminal */
	uint32_t     hups;          /* hangups so far, from 1: a file opened before the last is dead */
	tty_line_t   disc;          /* the line discipline, when not N_TTY; its own lock */
} serial_line_t;

/* who holds the output: ^S of the other end (IXON), a program (TCOOFF) */
#define SL_STOP_CHAR 1
#define SL_STOP_PROG 2

/* ops, tty: how another line discipline writes to the port (tty_line_init) */
void sl_init(serial_line_t *l, const tty_line_ops_t *ops, void *tty);
/* For tty_line_ops_t.changed: what N_TTY held is gone, num is c_line now */
void sl_disc_changed(serial_line_t *l, int num);
/* What a fresh port is, as on Linux: 8N1, CREAD, HUPCL, CLOCAL, ICRNL, IXON,
 * OPOST+ONLCR, canonical input with echo and signal characters, at baud. */
void sl_defaults(serial_line_t *l, uint32_t baud);
void sl_reset_input(serial_line_t *l);   /* lock held: nothing typed, nothing to echo */

static inline uint32_t sl_avail(const serial_line_t *l) { return (l->rh - l->rt) % SL_RXBUF; }
static inline uint32_t sl_room(const serial_line_t *l)  { return SL_RXBUF - 1 - sl_avail(l); }

/* One received byte, lock held. A signal for the caller to send to fg_pgrp once
 * the lock is let go, or 0. */
int  sl_input(serial_line_t *l, uint8_t c);
/* The same for one the wire damaged, or a break (c 0): how is SL_BAD_* */
enum { SL_BAD_BREAK = 1, SL_BAD_FRAME, SL_BAD_PARITY };
int  sl_input_bad(serial_line_t *l, uint8_t c, int how);
/* IXOFF: the character to send the other end now (stop as the buffer fills, start
 * once it has been read), or 0. Asked after input and after a read. */
uint8_t sl_flow_char(serial_line_t *l);
/* TCXONC. 0 or -errno; *send: a character to send even while the output is held.
 * The driver starts its output again afterwards. */
int  sl_flow_ioctl(serial_line_t *l, uint64_t arg, uint8_t *send);
/* The bytes waiting to be echoed into b (SL_ECHOBUF); how many */
uint32_t sl_echo_take(serial_line_t *l, uint8_t *b);
/* n bytes of output as the wire carries them (OPOST, ONLCR); out holds 2n */
uint32_t sl_output(const serial_line_t *l, const uint8_t *in, uint32_t n, uint8_t *out);

/* read(2) and poll(2) of a port open as f. tty and fops: what the port is as a
 * controlling terminal (process->ctty), for the job control check. */
ssize_t sl_read(serial_line_t *l, vfs_file_t *f, void *tty, vfs_fops_t *fops, void *buf, size_t len);
int     sl_poll(serial_line_t *l, vfs_file_t *f, int room);   /* room: a write could send now */
/* write(2) when another discipline has the line: 1, its result in *ret. First of all */
int     sl_disc_write(serial_line_t *l, vfs_file_t *f, const void *buf, size_t len, ssize_t *ret);
/* may f write now? 0, or -EIO (gone, hung up, an orphan in the background) or the signal's errno */
int     sl_write_check(serial_line_t *l, vfs_file_t *f, void *tty, vfs_fops_t *fops);
/* until the output is not held (^S, TCOOFF): 0, or -EAGAIN, -EINTR, -EIO. For a
 * driver that sends in write(2) itself; a wake-up of rxq has it look again. */
int     sl_wait_go(serial_line_t *l, vfs_file_t *f);
int     sl_file_dead(const serial_line_t *l, const vfs_file_t *f);

/* termios: t is the kernel's packed layout (termios_abi.h) */
void     sl_pack(serial_line_t *l, uint8_t *t, int two);
uint32_t sl_cflag_of(const uint8_t *t);
uint32_t sl_speed_of(serial_line_t *l, const uint8_t *t, int two);   /* the speed t asks for */
void     sl_set(serial_line_t *l, const uint8_t *t, uint32_t cflag, uint32_t speed, int flush);
uint32_t sl_baud(uint32_t cflag, uint32_t other);   /* CBAUD's speed; other for BOTHER */
uint32_t sl_baud_code(uint32_t baud);               /* the CBAUD value naming it, BOTHER for none */

/* The ioctls of the line discipline, and those that are the terminal's alone
 * (window size, controlling terminal, bytes waiting): 1 when cmd is one, its
 * result in *ret. Asked before the driver looks for its own. */
int sl_ioctl(serial_line_t *l, void *tty, vfs_fops_t *fops, uint32_t cmd, uint64_t arg, int *ret);
/* open(2) without O_NOCTTY by a session leader that has no terminal takes it */
void sl_open_ctty(serial_line_t *l, void *tty, vfs_fops_t *fops, int flags);
/* The line is lost: its session gets SIGHUP and SIGCONT and no longer has it,
 * files open on it read end of file and write EIO. New opens are live. */
void sl_hangup(serial_line_t *l, void *tty, int signals);

#endif
