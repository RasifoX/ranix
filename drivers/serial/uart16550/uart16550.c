/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* 16550 serial ports. A PC has up to four at the addresses IBM gave them; which
 * are there is asked (com_probe), and each found becomes /dev/ttyS0..3
 * (kernel/tty/serial_core.c). COM1 is also where the kernel's messages go, from
 * the first line of the boot, so its state is static and works before the rest. */
#include "uart16550.h"
#include <drivers/serial/uart.h>
#include <kernel/sync.h>
#include <drivers/irqchip/irqchip.h>
#include <asm/io.h>
#include <kernel/driver.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/serial_core.h>

#define COM1  0x3F8

/* registers, from the port's base */
#define THR   0
#define RBR   0
#define IER   1
#define FCR   2
#define IIR   2          /* read: bit 0 set = no interrupt pending */
#define LCR   3
#define MCR   4
#define LSR   5
#define MSR   6
#define SCR   7

#define LSR_RX_READY  0x01
#define LSR_ERRORS    0x1E       /* of the byte now at the front; a read clears them */
#define LSR_PARITY    0x04
#define LSR_FRAME     0x08
#define LSR_BREAK     0x10
#define LSR_TX_EMPTY  0x20       /* THRE: with the FIFO on, all 16 bytes free */
#define LSR_IDLE      0x40       /* and the last bit is on the wire */
#define IER_RX        0x01
#define IER_THRE      0x02
#define IER_MSR       0x08       /* a modem line changed */
#define MCR_DTR       0x01
#define MCR_RTS       0x02
#define MCR_OUT1      0x04
#define MCR_OUT2      0x08       /* on a PC: lets the interrupt out */
#define MCR_LOOP      0x10
#define LCR_BREAK     0x40
#define LCR_DLAB      0x80
#define BAUD_MAX      115200

#define IRQ_VEC(irq)  (0x20u + (irq))   /* the 8259's lines */

/* A program's output waits in the port's queue and the transmitter's interrupt
 * (THR empty) feeds it to the FIFO 16 bytes at a time, as Linux's 8250 does: the
 * writer polled the line itself before, 87 us a character at 115200, so 1 KB kept
 * a CPU 90 ms. The kernel's own messages stay polled (they must get out even if
 * the machine dies next) and send what is queued first, to keep the order. */
typedef struct {
	uart_port_t up;
	uint8_t     lcr;         /* the frame, without DLAB and break */
	uint8_t     irq_on;      /* interrupts are routed: IER may be used */
	uint8_t     ier;         /* wanted while irq_on, without THRE */
	uint8_t     armed;       /* IER has THRE: an interrupt will come */
	uint8_t     trial;       /* THRE asked for with nothing to send: the next tx_feed takes it back */
	uint8_t     brk;
	uint8_t     lsr_seen;    /* error bits a read of LSR for something else took */
} com_t;

static const uart_ops_t com_ops;
static com_t com1 = {
	.up = { .prefix = "ttyS", .index = 0, .console = 1, .major = 4, .minor = 64, .ops = &com_ops,
	        .driver = "serial", .type = 4 /* PORT_16550A */, .irq = 4, .fifo = 16, .clock = BAUD_MAX,
	        .base = COM1, .boot_baud = BAUD_MAX, UART_PORT_LOCKS },
	.lcr = 0x03,
};
static com_t *coms[4] = { &com1 };

static inline uint8_t rd(const com_t *c, int reg)            { return inb((uint16_t)(c->up.base + (unsigned)reg)); }
static inline void    wr(const com_t *c, int reg, uint8_t v) { outb((uint16_t)(c->up.base + (unsigned)reg), v); }

/* LSR read by the sending side: the receiving side still gets the byte's errors */
static uint8_t lsr(com_t *c)
{
	uint8_t v = rd(c, LSR);
	if (v & LSR_ERRORS) __atomic_or_fetch(&c->lsr_seen, v & LSR_ERRORS, __ATOMIC_RELAXED);
	return v;
}

void uart_init(void)
{
	uart16550_init();
}

void uart_putc(char c)     { uart16550_putc(c); }
char uart_getc(void)       { return uart16550_getc(); }
int  uart_has_data(void)   { return uart16550_has_data(); }

/* A machine with no COM1 floats the port to 0xFF, which reads as both "TX empty"
 * and "RX ready": every RX drain loop would then spin forever on phantom bytes.
 * Most laptops are this machine. Probed once; all paths go quiet if absent. */
static int uart_absent;

#define TX_WAIT_POLLS 100000   /* far above one 87 us character time */

/* LOCK HELD or alone: divisor, frame, FIFO */
static void com_setup(com_t *c)
{
	uint32_t div = c->up.ln.ospeed ? BAUD_MAX / c->up.ln.ospeed : 1;
	wr(c, IER, 0x00);
	c->armed = 0;
	wr(c, LCR, LCR_DLAB);
	wr(c, RBR, (uint8_t)div);
	wr(c, IER, (uint8_t)(div >> 8));
	wr(c, LCR, c->lcr);
	wr(c, FCR, 0xC7);          /* enable + clear FIFO, 14-byte threshold */
}

static uint8_t mcr_of(const com_t *c, uint32_t m)
{
	return (uint8_t)((m & TIOCM_DTR ? MCR_DTR : 0) | (m & TIOCM_RTS ? MCR_RTS : 0) | (m & TIOCM_OUT1 ? MCR_OUT1 : 0) |
	                 (c->irq_on || (m & TIOCM_OUT2) ? MCR_OUT2 : 0) | (m & TIOCM_LOOP ? MCR_LOOP : 0));
}

/* COM1, at boot and after a sleep (which it lost its registers in) */
void uart16550_init(void)
{
	if (rd(&com1, LSR) == 0xFF) {
		uart_absent = 1;
		return;
	}
	com1.irq_on = 0;               /* polled until uart16550_irq_init */
	com_setup(&com1);
	wr(&com1, MCR, MCR_DTR | MCR_RTS);
}

/* The transmitter took no byte for a whole wait: bytes are dropped at once,
 * not waited for, until it empties again. Absent (no UART at all) is decided
 * once, at init, from the port; a transmitter that stalls is a slow line, not
 * a missing one. It was taken for missing, and the console went dark for the
 * rest of the boot: QEMU holds THR while the far end of a socket serial does
 * not read, and a reader busy for a moment (12-21: the 0.9.4 try ISO under
 * OVMF, half a line, then nothing for 7 min) silenced every later message. */
static int tx_stalled;

/* LOCK HELD (or before the interrupt is set up): one byte, polled; never
 * blocks the console past one wait */
static void put_polled(char ch)
{
	if (tx_stalled) {
		if (!(lsr(&com1) & LSR_TX_EMPTY)) return;   /* still stalled: this byte is lost */
		tx_stalled = 0;
	}
	for (int i = 0; !(lsr(&com1) & LSR_TX_EMPTY); i++) {
		if (i == TX_WAIT_POLLS) {
			tx_stalled = 1;
			return;
		}
	}
	wr(&com1, THR, (uint8_t)ch);
}

/* LOCK HELD: the FIFO filled from the queue if the transmitter is empty, and
 * the THRE interrupt asked for while anything is left. Received bytes go first:
 * what a looped port sends it receives, and a full FIFO on top of one not yet
 * read would be lost. The interrupt that reads them sends then. */
static void tx_feed(uart_port_t *up)
{
	com_t *c = (com_t *)up;
	uint8_t b;
	if (!c->irq_on) {              /* COM1 without an interrupt: sent here and now */
		while (uart_tx_next(up, &b)) put_polled((char)b);
		return;
	}
	if ((lsr(c) & (LSR_TX_EMPTY | LSR_RX_READY)) == LSR_TX_EMPTY)
		for (uint32_t i = 0; i < up->fifo && uart_tx_next(up, &b); i++) wr(c, THR, b);
	int want = uart_tx_any(up);
	if (want != c->armed || c->trial) {
		wr(c, IER, (uint8_t)(c->ier | (want ? IER_THRE : 0)));
		c->armed = (uint8_t)want;
		c->trial = 0;
	}
}

void uart16550_putc(char c)
{
	uart_port_t *up = &com1.up;
	if (uart_absent) return;
	uint8_t b;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	while (uart_tx_next(up, &b)) put_polled((char)b);
	put_polled(c);
	spin_unlock_irq(&up->tx_lock, f);
}

static void tx_queue(char c, int may_sleep)
{
	uart_port_t *up = &com1.up;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	while (up->tx_head - up->tx_tail >= UART_TXQ) {
		if (may_sleep) {
			tx_feed(up);
			sleep_on_locked(&up->tx_wq, &up->tx_lock, f);
			f = spin_lock_irq(&up->tx_lock);
		} else {
			put_polled((char)up->tx[up->tx_tail++ % UART_TXQ]);   /* an interrupt's echo: make room itself */
		}
	}
	up->tx[up->tx_head++ % UART_TXQ] = (uint8_t)c;
	if (!com1.armed) tx_feed(up);
	spin_unlock_irq(&up->tx_lock, f);
}

void uart_tty_write(const char *s, size_t n, int may_sleep)
{
	if (uart_absent) return;
	if (!com1.irq_on) {
		for (size_t i = 0; i < n; i++) {
			if (s[i] == '\n') uart16550_putc('\r');
			uart16550_putc(s[i]);
		}
		return;
	}
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '\n') tx_queue('\r', may_sleep);
		tx_queue(s[i], may_sleep);
	}
}

int uart16550_has_data(void)
{
	if (uart_absent) return 0;
	return rd(&com1, LSR) & LSR_RX_READY;
}

char uart16550_getc(void)
{
	while (!uart16550_has_data());
	return (char)rd(&com1, RBR);
}

static int drv_read(void *buf, size_t len)
{
	char *p = buf;
	size_t i;
	for (i = 0; i < len && uart16550_has_data(); i++)
		p[i] = uart16550_getc();
	return (int)i;
}

static int drv_write(const void *buf, size_t len)
{
	const char *p = buf;
	for (size_t i = 0; i < len; i++)
		uart16550_putc(p[i]);
	return (int)len;
}

static driver_t uart16550_driver = {
	.name        = "uart16550",
	.type        = DRIVER_TYPE_SERIAL,
	.init        = 0,
	.read        = drv_read,
	.write       = drv_write,
	.ioctl       = 0,
	.initialized = 1,
};

/* ---- the ports as terminals ---- */

static int com_start(uart_port_t *up)
{
	com_t *c = (com_t *)up;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	if (!up->console) com_setup(c);
	c->ier = IER_RX | IER_MSR;
	if (c->irq_on) wr(c, IER, (uint8_t)(c->ier | (c->armed ? IER_THRE : 0)));
	(void)rd(c, MSR);
	spin_unlock_irq(&up->tx_lock, f);
	return 0;
}

static void com_stop(uart_port_t *up)
{
	com_t *c = (com_t *)up;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	c->ier = up->console ? IER_RX : 0;
	if (c->irq_on) wr(c, IER, (uint8_t)(c->ier | (c->armed ? IER_THRE : 0)));
	spin_unlock_irq(&up->tx_lock, f);
}

/* The nearest speed the divisor gives. It is changed with the transmitter empty,
 * or the byte on the wire would be cut. */
static void com_set_line(uart_port_t *up, uint32_t *cflag, uint32_t *baud)
{
	com_t *c = (com_t *)up;
	uint32_t cf = *cflag, div = (BAUD_MAX + *baud / 2) / *baud;
	if (div < 1) div = 1;
	if (div > 0xFFFF) div = 0xFFFF;
	uint8_t lcr = (uint8_t)((cf & 0x30) >> 4);          /* CSIZE */
	if (cf & 0x40) lcr |= 0x04;                         /* CSTOPB */
	if (cf & 0x100) lcr |= (uint8_t)(0x08 | (cf & 0x200 ? 0 : 0x10) | (cf & 0x40000000 ? 0x20 : 0));   /* PARENB, PARODD, CMSPAR */
	uint64_t f = spin_lock_irq(&up->tx_lock);
	for (int i = 0; i < TX_WAIT_POLLS && !(lsr(c) & LSR_IDLE); i++) ;
	c->lcr = lcr;
	wr(c, LCR, (uint8_t)(lcr | LCR_DLAB));
	wr(c, RBR, (uint8_t)div);
	wr(c, IER, (uint8_t)(div >> 8));
	wr(c, LCR, (uint8_t)(lcr | (c->brk ? LCR_BREAK : 0)));
	spin_unlock_irq(&up->tx_lock, f);
	/* a standard speed's divisor is exact by name (134.5, 1800); others tell what they got */
	if (BAUD_MAX / div != *baud && BAUD_MAX / *baud != div) *baud = BAUD_MAX / div;
}

static void com_set_mctrl(uart_port_t *up, uint32_t m)
{
	com_t *c = (com_t *)up;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	wr(c, MCR, mcr_of(c, m));
	spin_unlock_irq(&up->tx_lock, f);
}

static uint32_t msr_lines(uint8_t m)
{
	return (m & 0x10 ? TIOCM_CTS : 0) | (m & 0x20 ? TIOCM_DSR : 0) | (m & 0x40 ? TIOCM_RNG : 0) | (m & 0x80 ? TIOCM_CAR : 0);
}

static uint32_t com_get_mctrl(uart_port_t *up) { return msr_lines(rd((com_t *)up, MSR)); }

static void com_set_break(uart_port_t *up, int on)
{
	com_t *c = (com_t *)up;
	uint64_t f = spin_lock_irq(&up->tx_lock);
	c->brk = on != 0;
	wr(c, LCR, (uint8_t)(c->lcr | (on ? LCR_BREAK : 0)));
	spin_unlock_irq(&up->tx_lock, f);
}

static int com_tx_idle(uart_port_t *up) { return (lsr((com_t *)up) & LSR_IDLE) != 0; }

static const uart_ops_t com_ops = {
	.start = com_start, .stop = com_stop, .set_line = com_set_line, .set_mctrl = com_set_mctrl,
	.get_mctrl = com_get_mctrl, .set_break = com_set_break, .tx_start = tx_feed, .tx_idle = com_tx_idle,
};

/* ---- interrupts ---- */

static void com_service(com_t *c)
{
	uart_port_t *up = &c->up;
	uint64_t rf;
	if (serial_rx_begin(up, &rf)) {          /* else the holder empties the FIFO */
		uint8_t l;
		while ((l = rd(c, LSR)) & LSR_RX_READY) {
			l |= __atomic_exchange_n(&c->lsr_seen, 0, __ATOMIC_RELAXED);
			serial_rx(up, rd(c, RBR), l & LSR_BREAK ? UART_BREAK : l & LSR_FRAME ? UART_FRAME : l & LSR_PARITY ? UART_PARITY : 0);
		}
		serial_rx_end(up, rf);
	}
	if (c->ier & IER_MSR) {
		uint8_t m = rd(c, MSR);
		if (m & 0x08) serial_dcd(up, (m & 0x80) != 0);
	}
	if (c->irq_on) {
		uint64_t f = spin_lock_irq(&up->tx_lock);
		uint32_t was = up->tx_tail;
		tx_feed(up);
		int room = was != up->tx_tail && up->tx_head - up->tx_tail <= UART_TXQ - 512;
		spin_unlock_irq(&up->tx_lock, f);
		if (room) serial_tx_room(up);
	}
}

/* The line is edge-triggered and two ports may share it: until none of them says
 * an interrupt is pending, or the cause left standing keeps the line up and no
 * new edge ever comes. A port that never gets quiet lets other work in: its
 * interrupts off and on make that edge. */
static void com_line(int irq)
{
	for (int k = 0; k < 8; k++) {
		int again = 0;
		for (int i = 0; i < 4; i++) {
			com_t *c = coms[i];
			if (!c || c->up.irq != irq || (!c->irq_on && k)) continue;
			com_service(c);
			if (!(rd(c, IIR) & 0x01)) again = 1;
		}
		if (!again) return;
	}
	for (int i = 0; i < 4; i++) {
		com_t *c = coms[i];
		if (!c || c->up.irq != irq || !c->irq_on) continue;
		uint64_t f = spin_lock_irq(&c->up.tx_lock);
		wr(c, IER, 0);
		wr(c, IER, (uint8_t)(c->ier | (c->armed ? IER_THRE : 0)));
		spin_unlock_irq(&c->up.tx_lock, f);
	}
}

static void irq4_handler(void) { com_line(4); }
static void irq3_handler(void) { com_line(3); }

/* boards that route no UART interrupt read it from the tick */
void uart16550_poll(void)
{
	if (!uart_absent) com_service(&com1);
}

/* c's interrupts on: again after a sleep, with what was set before it */
static void com_irq_on(com_t *c)
{
	uint64_t f = spin_lock_irq(&c->up.tx_lock);
	c->irq_on = 1;
	c->armed = 0;
	wr(c, MCR, mcr_of(c, c->up.mctrl | (c->up.console ? TIOCM_DTR | TIOCM_RTS : 0)));
	wr(c, IER, c->ier);
	tx_feed(&c->up);
	/* One interrupt now, for nothing: the transmitter is empty and says so when it is
	 * asked. Without it the tick reads a console that nobody types at a thousand times
	 * a second for ever, since no byte ever shows that the line works (tty_rx_begin). */
	if (c->up.console && !c->armed) {
		c->trial = 1;
		wr(c, IER, (uint8_t)(c->ier | IER_THRE));
	}
	spin_unlock_irq(&c->up.tx_lock, f);
}

void uart16550_irq_init(void)
{
	if (!uart_absent) {
		if (!com1.ier) com1.ier = IER_RX;
		irq_register(IRQ_VEC(4), irq4_handler, "serial");
		irqchip_enable_irq(IRQ_VEC(4));
		com_irq_on(&com1);
	}
	for (int i = 1; i < 4; i++) {            /* none yet at boot: this is a wake-up */
		if (!coms[i]) continue;
		com_setup(coms[i]);
		com_irq_on(coms[i]);
	}
}

/* ---- which are there ---- */

/* Is a UART at base? Its scratch register keeps a value, its interrupt enables
 * have no high half, and looped back its modem outputs show at its inputs. An
 * empty address answers none of these. The FIFO's depth, or 0 for no UART. */
static uint32_t com_probe(uint16_t base)
{
	if (inb(base + LSR) == 0xFF) return 0;
	uint8_t ier = inb(base + IER), mcr = inb(base + MCR);
	int ok = 1;
	outb(base + IER, 0x00);
	for (int v = 0x5A; ok && v <= 0xA5; v += 0xA5 - 0x5A) {
		outb(base + SCR, (uint8_t)v);
		ok = inb(base + SCR) == v;
	}
	ok = ok && !(inb(base + IER) & 0x0F);
	if (ok) {
		outb(base + MCR, MCR_LOOP | MCR_OUT2 | MCR_RTS);
		ok = (inb(base + MSR) & 0xF0) == 0x90;   /* DCD and CTS */
	}
	outb(base + MCR, ok ? 0 : mcr);
	if (!ok) {
		outb(base + IER, ier);
		return 0;
	}
	outb(base + FCR, 0x01);
	uint32_t fifo = (inb(base + IIR) & 0xC0) == 0xC0 ? 16 : 1;
	outb(base + FCR, 0x00);
	return fifo;
}

#ifdef __x86_64__
/* the other three a PC may have */
static void com_find(void)
{
	static const struct { uint16_t base; uint8_t irq; } at[4] = { { COM1, 4 }, { 0x2F8, 3 }, { 0x3E8, 4 }, { 0x2E8, 3 } };
	for (int i = 1; i < 4; i++) {
		uint32_t fifo = com_probe(at[i].base);
		com_t *c = fifo ? kmalloc(sizeof *c) : NULL;
		if (!c) continue;
		memset(c, 0, sizeof *c);
		c->up.prefix = "ttyS";
		c->up.index = (uint8_t)i;
		c->up.major = 4;
		c->up.minor = (uint16_t)(64 + i);
		c->up.ops = &com_ops;
		c->up.driver = "serial";
		c->up.type = fifo > 1 ? 4 : 2;       /* PORT_16550A, PORT_16450 */
		c->up.irq = at[i].irq;
		c->up.fifo = fifo;
		c->up.clock = BAUD_MAX;
		c->up.base = at[i].base;
		c->up.tx_lock = c->up.rx_lock = (spinlock_t)SPINLOCK_INIT;
		wait_queue_init(&c->up.tx_wq);
		c->lcr = 0x03;
		serial_port_add(&c->up);
		coms[i] = c;
		irq_register(IRQ_VEC(at[i].irq), at[i].irq == 4 ? irq4_handler : irq3_handler, "serial");
		irqchip_enable_irq(IRQ_VEC(at[i].irq));
		com_irq_on(c);
		kprintf(KERN_INFO "%s: 16550 at 0x%x, irq %d, fifo %u\n", c->up.name, at[i].base, at[i].irq, fifo);
	}
}
#else
static void com_find(void) { }           /* the board has the one it starts on */
#endif

void uart16550_register(void)
{
	driver_register(&uart16550_driver);
	if (!uart_absent) serial_port_add(&com1.up);
	com_find();
}
