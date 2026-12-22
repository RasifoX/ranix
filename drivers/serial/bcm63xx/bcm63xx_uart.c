/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The Broadcom BCM63xx UART (BCM6328, 6362, 63268/63168...): a 32-byte FIFO
 * behind six registers. Left as the boot loader set it up (115200 8N1); read
 * from the tick where no interrupt is routed. Register layout as Linux's
 * include/linux/serial_bcm63xx.h. */
#include <drivers/serial/uart.h>
#include <drivers/serial/bcm63xx_uart.h>
#include <kernel/driver.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/serial_core.h>
#include <uapi/types.h>

#define UART_CTL     0x00
#define UART_MCTL    0x08
#define UART_FIFO    0x14
#define MCTL_RXFILL(m) (((m) >> 16) & 0x1f)
#define MCTL_TXFILL(m) (((m) >> 24) & 0x1f)
#define TX_FIFO_SIZE 16

static volatile uint32_t *base;

static inline uint32_t rd(unsigned off) { return base[off / 4]; }
static inline void wr(unsigned off, uint32_t v) { base[off / 4] = v; }

void bcm63xx_uart_setup(uintptr_t kseg1_base) { base = (volatile uint32_t *)kseg1_base; }

void uart_init(void) { }

void uart_putc(char c)
{
	if (!base) return;
	while (MCTL_TXFILL(rd(UART_MCTL)) >= TX_FIFO_SIZE - 1) ;
	wr(UART_FIFO, (uint8_t)c);
}

int uart_has_data(void) { return base && MCTL_RXFILL(rd(UART_MCTL)) != 0; }

char uart_getc(void)
{
	while (!uart_has_data()) ;
	return (char)(rd(UART_FIFO) & 0xff);
}

/* The port as a terminal. Its speed and frame stay the boot loader's. */
static int      u_start(uart_port_t *p) { (void)p; return 0; }
static void     u_stop(uart_port_t *p) { (void)p; }
static void     u_set_line(uart_port_t *p, uint32_t *cflag, uint32_t *baud)
{
	*cflag = (*cflag & ~(uint32_t)0x370) | 0x30;   /* 8N1 */
	*baud = p->boot_baud;
}
static void     u_set_mctrl(uart_port_t *p, uint32_t m) { (void)p; (void)m; }   /* no modem lines are wired */
static uint32_t u_get_mctrl(uart_port_t *p) { (void)p; return TIOCM_CAR | TIOCM_DSR | TIOCM_CTS; }
static void     u_set_break(uart_port_t *p, int on) { (void)p; (void)on; }
static void     u_tx_start(uart_port_t *p)
{
	uint8_t c;
	while (uart_tx_next(p, &c)) uart_putc((char)c);
}
static int      u_tx_idle(uart_port_t *p) { (void)p; return !base || MCTL_TXFILL(rd(UART_MCTL)) == 0; }

static const uart_ops_t u_ops = {
	.start = u_start, .stop = u_stop, .set_line = u_set_line, .set_mctrl = u_set_mctrl,
	.get_mctrl = u_get_mctrl, .set_break = u_set_break, .tx_start = u_tx_start, .tx_idle = u_tx_idle,
};
static uart_port_t port0 = {
	.prefix = "ttyS", .index = 0, .console = 1, .major = 4, .minor = 64, .ops = &u_ops, .driver = "bcm63xx_uart",
	.type = 95 /* PORT_BCM63XX */, .fifo = TX_FIFO_SIZE, .clock = 115200, .boot_baud = 115200, UART_PORT_LOCKS
};

void bcm63xx_uart_poll(void)
{
	uint64_t rf;
	if (!serial_rx_begin(&port0, &rf)) return;   /* the holder empties the FIFO */
	while (uart_has_data()) serial_rx(&port0, (uint8_t)(rd(UART_FIFO) & 0xff), 0);
	serial_rx_end(&port0, rf);
}

static int drv_write(const void *buf, size_t len)
{
	const char *s = buf;
	for (size_t i = 0; i < len; i++) uart_putc(s[i]);
	return (int)len;
}

static int drv_read(void *buf, size_t len)
{
	char *d = buf;
	size_t n = 0;
	while (n < len && uart_has_data()) d[n++] = (char)(rd(UART_FIFO) & 0xff);
	return (int)n;
}

static driver_t bcm63xx_uart_driver = {
	.name  = "bcm63xx-uart",
	.read  = drv_read,
	.write = drv_write,
};

void bcm63xx_uart_register(void)
{
	driver_register(&bcm63xx_uart_driver);
	if (!base) return;
	port0.base = (uintptr_t)base;
	serial_port_add(&port0);
}
