/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include "uart16550.h"
#include <drivers/serial/uart.h>
#include <kernel/sync.h>
#include <drivers/irqchip/irqchip.h>
#include <asm/io.h>
#include <kernel/driver.h>
#include <kernel/irq.h>
#include <kernel/tty/tty_core.h>

#define COM1  0x3F8

#define THR   (COM1 + 0)
#define RBR   (COM1 + 0)
#define IER   (COM1 + 1)
#define FCR   (COM1 + 2)
#define IIR   (COM1 + 2)          /* read: bit 0 set = no interrupt pending */
#define LCR   (COM1 + 3)
#define MCR   (COM1 + 4)
#define LSR   (COM1 + 5)

#define LSR_TX_EMPTY  0x20       /* THRE: with the FIFO on, all 16 bytes free */
#define IER_RX        0x01
#define IER_THRE      0x02
#define TX_FIFO       16
#define LSR_RX_READY  0x01

#define COM1_VEC  0x24   /* PIC IRQ4 → vector 0x24 */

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

/* A program's output waits here and the transmitter's interrupt (THR empty)
 * feeds it to the FIFO 16 bytes at a time, as Linux's 8250 does: the writer
 * polled the line itself before, 87 us a character at 115200, so 1 KB kept a
 * CPU 90 ms. The kernel's own messages stay polled (they must get out even if
 * the machine dies next) and send what is queued first, to keep the order. */
#define TXQ 4096
static char         txq[TXQ];
static uint32_t     tx_head, tx_tail;        /* free-running; tail is sent */
static spinlock_t   tx_lock = SPINLOCK_INIT;
static wait_queue_t tx_wq = WAIT_QUEUE_INIT;
static int          tx_irq;                  /* THRE interrupt routed */
static int          tx_armed;                /* IER has THRE: an interrupt will come */

#define TX_WAIT_POLLS 100000   /* far above one 87 us character time */

void uart16550_init(void)
{
	if (inb(LSR) == 0xFF) {
		uart_absent = 1;
		return;
	}
	outb(IER, 0x00);          /* disable interrupts */
	tx_irq = 0;               /* polled until uart16550_irq_init (resume too) */
	tx_armed = 0;
	outb(LCR, 0x80);          /* enable DLAB */
	outb(RBR, 0x01);          /* baud divisor low: 115200 */
	outb(IER, 0x00);          /* baud divisor high */
	outb(LCR, 0x03);          /* 8N1, clear DLAB */
	outb(FCR, 0xC7);          /* enable + clear FIFO, 14-byte threshold */
	outb(MCR, 0x03);          /* DTR + RTS */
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
static void put_polled(char c)
{
	if (tx_stalled) {
		if (!(inb(LSR) & LSR_TX_EMPTY)) return;   /* still stalled: this byte is lost */
		tx_stalled = 0;
	}
	for (int i = 0; !(inb(LSR) & LSR_TX_EMPTY); i++) {
		if (i == TX_WAIT_POLLS) {
			tx_stalled = 1;
			return;
		}
	}
	outb(THR, (uint8_t)c);
}

/* LOCK HELD: the FIFO filled from the queue if the transmitter is empty, and
 * the THRE interrupt asked for while anything is left */
static void tx_feed(void)
{
	if (inb(LSR) & LSR_TX_EMPTY)
		for (int i = 0; i < TX_FIFO && tx_tail != tx_head; i++)
			outb(THR, (uint8_t)txq[tx_tail++ % TXQ]);
	int want = tx_tail != tx_head;
	if (want != tx_armed) {
		outb(IER, (uint8_t)(IER_RX | (want ? IER_THRE : 0)));
		tx_armed = want;
	}
}

void uart16550_putc(char c)
{
	if (uart_absent) return;
	uint64_t f = spin_lock_irq(&tx_lock);
	while (tx_tail != tx_head && !uart_absent) put_polled(txq[tx_tail++ % TXQ]);
	if (!uart_absent) put_polled(c);
	spin_unlock_irq(&tx_lock, f);
}

static void tx_queue(char c, int may_sleep)
{
	uint64_t f = spin_lock_irq(&tx_lock);
	while (tx_head - tx_tail >= TXQ && !uart_absent) {
		if (may_sleep) {
			tx_feed();
			sleep_on_locked(&tx_wq, &tx_lock, f);
			f = spin_lock_irq(&tx_lock);
		} else {
			put_polled(txq[tx_tail++ % TXQ]);   /* an interrupt's echo: make room itself */
		}
	}
	if (!uart_absent) {
		txq[tx_head++ % TXQ] = c;
		if (!tx_armed) tx_feed();
	}
	spin_unlock_irq(&tx_lock, f);
}

void uart_tty_write(const char *s, size_t n, int may_sleep)
{
	if (uart_absent) return;
	if (!tx_irq) {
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
	return inb(LSR) & LSR_RX_READY;
}

char uart16550_getc(void)
{
	while (!uart16550_has_data());
	return (char)inb(RBR);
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

void uart16550_register(void)
{
	driver_register(&uart16550_driver);
}

/* Until IIR says nothing is pending: IRQ4 is edge-triggered, and a cause
 * left standing keeps the line up, so no new edge would ever come. */
static void uart16550_irq_handler(void)
{
	for (int k = 0; k < 8; k++) {
		uint64_t rf;
		if (tty_rx_begin(&rf)) {          /* else the holder empties the FIFO */
			while (inb(LSR) & LSR_RX_READY)
				tty_input_char((char)inb(RBR));
			tty_rx_end(rf);
		}
		if (tx_irq) {
			uint64_t f = spin_lock_irq(&tx_lock);
			tx_feed();
			int room = tx_head - tx_tail < TXQ;
			spin_unlock_irq(&tx_lock, f);
			if (room) wake_up(&tx_wq);
		}
		if (inb(IIR) & 0x01) break;
	}
}

/* boards that route no UART interrupt read it from the tick */
void uart16550_poll(void)
{
	if (!uart_absent) uart16550_irq_handler();
}

void uart16550_irq_init(void)
{
	if (uart_absent) return;
	outb(MCR, 0x0B);          /* DTR + RTS + OUT2 (gate IRQ to PIC) */
	outb(IER, IER_RX);        /* received data; THR empty when output is queued */
	irq_register(COM1_VEC, uart16550_irq_handler, "serial");
	irqchip_enable_irq(COM1_VEC);
	uint64_t f = spin_lock_irq(&tx_lock);
	tx_irq = 1;
	tx_armed = 0;
	tx_feed();
	spin_unlock_irq(&tx_lock, f);
}
