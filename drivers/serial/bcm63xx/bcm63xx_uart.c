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

void bcm63xx_uart_poll(void)
{
	uint64_t rf;
	if (!tty_rx_begin(&rf)) return;   /* the holder empties the FIFO */
	while (uart_has_data()) tty_input_char((char)(rd(UART_FIFO) & 0xff));
	tty_rx_end(rf);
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

void bcm63xx_uart_register(void) { driver_register(&bcm63xx_uart_driver); }
