/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TTY_SERIAL_CORE_H
#define KERNEL_TTY_SERIAL_CORE_H

#include <uapi/types.h>
#include <kernel/sync.h>
#include <kernel/tty/serial_line.h>

/* The machine's own serial ports as terminals: /dev/ttyS0.. for 16550s and the
 * BCM63xx, /dev/ttyAMA0 for a PL011. A driver fills a uart_port for each port it
 * finds, gives it the few operations below and brings received bytes in; the
 * device node, open and close, termios, the modem lines, hangup, /sys/class/tty
 * and /proc/tty/drivers are here, the same for all of them.
 *
 * The port the kernel talks on is also a port like the others. While no program
 * has it open it stays what it was: a second keyboard and a copy of the screen
 * for the VT in front. Once one has, input goes to that program alone and the
 * copy stops, so a login there does not mix with the one on the screen. The
 * kernel's own messages go out in between, as on any serial console. */

#define UART_TXQ 4096           /* output waiting for the transmitter; a power of two */

#define TIOCM_DTR  0x0002
#define TIOCM_RTS  0x0004
#define TIOCM_CTS  0x0020
#define TIOCM_CAR  0x0040
#define TIOCM_RNG  0x0080
#define TIOCM_DSR  0x0100
#define TIOCM_OUT1 0x2000
#define TIOCM_OUT2 0x4000
#define TIOCM_LOOP 0x8000

enum { UART_BREAK = SL_BAD_BREAK, UART_FRAME = SL_BAD_FRAME, UART_PARITY = SL_BAD_PARITY };   /* what a received byte came with */

struct uart_port;

typedef struct uart_ops {
	/* received bytes wanted, and no longer. The kernel's own port keeps
	 * receiving after stop. */
	int      (*start)(struct uart_port *p);
	void     (*stop)(struct uart_port *p);
	/* speed and frame; both come back as the port really set them */
	void     (*set_line)(struct uart_port *p, uint32_t *cflag, uint32_t *baud);
	void     (*set_mctrl)(struct uart_port *p, uint32_t tiocm);
	uint32_t (*get_mctrl)(struct uart_port *p);        /* the input lines */
	void     (*set_break)(struct uart_port *p, int on);
	/* tx_lock held: send what uart_tx_next gives, and either all of it or have
	 * an interrupt come that goes on (and says serial_tx_room when there is some) */
	void     (*tx_start)(struct uart_port *p);
	int      (*tx_idle)(struct uart_port *p);          /* the last bit has left */
} uart_ops_t;

typedef struct uart_port {
	/* the driver's, before serial_port_add */
	const char       *prefix;       /* "ttyS" */
	uint8_t           index;        /* 0: ttyS0 */
	uint8_t           console;      /* what uart_putc writes to */
	uint16_t          minor;        /* of major */
	uint8_t           major;
	const uart_ops_t *ops;
	const char       *driver;       /* /proc/tty/drivers' name for it */
	int               type, irq;    /* TIOCGSERIAL: PORT_*, the interrupt line */
	uint32_t          fifo, clock;  /* bytes; the fastest speed it divides down from */
	uint64_t          base;         /* an I/O port below 64K, else a register address */
	uint32_t          boot_baud;    /* the speed it is running at, 0: not set up */

	/* serial_core's */
	char              name[12];
	serial_line_t     ln;
	mutex_t           cfg;          /* open, close, termios, modem lines */
	int               opens;
	uint8_t           excl, named;  /* named: console= gives it */
	uint32_t          mctrl;        /* the outputs, TIOCM_* */
	uint32_t          brk, frame, parity, dcd, rxn, txn, drops;
	wait_queue_t      dcd_wq;
	spinlock_t        rx_lock;
	uint8_t           rx_took;      /* this round brought the line a byte */
	uint8_t           dn, dbuf[64]; /* this round's bytes for a line discipline other than N_TTY */

	spinlock_t        tx_lock;
	wait_queue_t      tx_wq;
	uint32_t          tx_head, tx_tail;   /* free-running; tail is sent */
	uint8_t           tx[UART_TXQ];
	uint8_t           xchar;        /* a ^S or ^Q for the other end: goes first, and while stopped */
	struct uart_port *next;
} uart_port_t;

/* A static port, usable for the kernel's messages before anything is set up */
#define UART_PORT_LOCKS .tx_lock = SPINLOCK_INIT, .tx_wq = WAIT_QUEUE_INIT, .rx_lock = SPINLOCK_INIT

/* tx_lock held: is there anything to send, and the next byte of it */
static inline int uart_tx_any(const uart_port_t *p)
{
	return p->xchar || (p->tx_tail != p->tx_head && !p->ln.stopped);
}

static inline int uart_tx_next(uart_port_t *p, uint8_t *c)
{
	if (!uart_tx_any(p)) return 0;
	*c = p->xchar ? p->xchar : p->tx[p->tx_tail++ % UART_TXQ];
	p->xchar = 0;
	return 1;
}

/* The port becomes a terminal with its node. After devfs is there. */
void serial_port_add(uart_port_t *p);

/* Received bytes: begin, each byte, end. begin is 0 when another CPU is already
 * emptying this port: leave the bytes to it. */
int  serial_rx_begin(uart_port_t *p, uint64_t *flags);
void serial_rx(uart_port_t *p, uint8_t c, int how);
void serial_rx_end(uart_port_t *p, uint64_t flags);
void serial_dcd(uart_port_t *p, int on);     /* the carrier came or went */
void serial_tx_room(uart_port_t *p);         /* output left: 512 bytes or more fit. No lock held */

/* The kernel port's bytes read by polling (uart_getc): 1 when a program has the
 * port open and got it, 0 when it is the VT's. done: after the last. */
int  serial_console_input(char c);
void serial_console_input_done(void);
/* does the screen's text still go to the kernel port? cons: written to /dev/console */
int  serial_console_mirror(int cons);

/* vhangup(2) for a session on tty: 1 when tty is a serial port */
int  serial_vhangup(void *tty);

/* /sys/class/tty and /proc/tty/drivers: the i'th port, NULL past the last */
const uart_port_t *serial_port_nth(int i);
int  serial_consoles(char *buf, int size);      /* console/active: "tty0 ttyS0\n" */
int  serial_proc_consoles(char *buf, int size); /* /proc/consoles: the preferred one first */
int  serial_drivers(char *buf, int size);

#endif
