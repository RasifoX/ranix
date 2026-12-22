/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <drivers/serial/pl011.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/board.h>
#include <kernel/driver.h>
#include <kernel/irq.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/serial_core.h>
#include <kernel/lib/string.h>

static uint64_t uart_base;

#define DR       (*(volatile unsigned int *)(uart_base + 0x00))
#define FR       (*(volatile unsigned int *)(uart_base + 0x18))
#define IBRD     (*(volatile unsigned int *)(uart_base + 0x24))
#define FBRD     (*(volatile unsigned int *)(uart_base + 0x28))
#define LCR_H    (*(volatile unsigned int *)(uart_base + 0x2C))
#define CR       (*(volatile unsigned int *)(uart_base + 0x30))
#define IMSC     (*(volatile unsigned int *)(uart_base + 0x38))
#define MIS      (*(volatile unsigned int *)(uart_base + 0x40))
#define ICR      (*(volatile unsigned int *)(uart_base + 0x44))
#define TXFF     (1 << 5)
#define RXFE     (1 << 4)
#define RXI      (1 << 4)   /* RX + RX-timeout interrupt (IMSC/MIS bit 4 / 6) */
#define RTI      (1 << 6)
#define FR_CTS   (1 << 0)
#define FR_DSR   (1 << 1)
#define FR_DCD   (1 << 2)
#define FR_BUSY  (1 << 3)
#define FR_RI    (1 << 8)
#define DR_FE    (1 << 8)   /* what a received byte came with */
#define DR_PE    (1 << 9)
#define DR_BE    (1 << 10)
#define LCR_BRK  0x01
#define LCR_FEN  0x10
#define CR_LBE   (1 << 7)
#define CR_DTR   (1 << 10)
#define CR_RTS   (1 << 11)

/* QEMU virt PL011 SPI 1 → GIC INTID 33 */
#define PL011_IRQ  33

void uart_init(void) {
    uart_base = board_get_config()->uart_base;
}

void uart_putc(char c) {
    while (FR & TXFF);
    DR = c;
}

void uart_puts(const char *s) {
    while (*s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s++);
    }
}

int uart_has_data(void) {
    return !(FR & RXFE);
}

char uart_getc(void) {
    while (FR & RXFE);
    return (char)DR;
}

static int pl011_drv_read(void *buf, size_t len)
{
    char *p = (char *)buf;
    size_t i;
    for (i = 0; i < len; i++) {
        if (FR & RXFE) break;
        p[i] = (char)DR;
    }
    return (int)i;
}

static int pl011_drv_write(const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    for (size_t i = 0; i < len; i++)
        uart_putc(p[i]);
    return (int)len;
}

static driver_t pl011_driver = {
    .name = "pl011",
    .type = DRIVER_TYPE_SERIAL,
    .init = 0,
    .read = pl011_drv_read,
    .write = pl011_drv_write,
    .ioctl = 0,
    .initialized = 1,
};

/* ---- the port as a terminal: /dev/ttyAMA0 ---- */

#define BOOT_BAUD 115200

static uint32_t clk;   /* the clock its divisor counts, 4 * baud * divisor/64 */

static int pl_start(uart_port_t *p) { (void)p; return 0; }     /* it always receives: the kernel's port */
static void pl_stop(uart_port_t *p) { (void)p; }

static void pl_set_line(uart_port_t *p, uint32_t *cflag, uint32_t *baud)
{
    uint32_t cf = *cflag, div = (uint32_t)(((uint64_t)clk * 4 + *baud / 2) / *baud);
    if (div < 64) div = 64;
    if (div > 0xFFFF * 64u) div = 0xFFFF * 64u;
    uint32_t l = LCR_FEN | ((cf & 0x30) << 1);                         /* CSIZE */
    if (cf & 0x40) l |= 0x08;                                          /* CSTOPB */
    if (cf & 0x100) l |= 0x02u | (cf & 0x200 ? 0 : 0x04) | (cf & 0x40000000 ? 0x80 : 0);
    uint64_t f = spin_lock_irq(&p->tx_lock);
    for (int i = 0; i < 1000000 && (FR & FR_BUSY); i++) ;
    uint32_t cr = CR;
    CR = cr & ~1u;             /* the divisor is taken with the port off, at the LCR_H write */
    IBRD = div >> 6;
    FBRD = div & 63;
    LCR_H = l;
    CR = cr;
    spin_unlock_irq(&p->tx_lock, f);
    uint32_t got = (uint32_t)((uint64_t)clk * 4 / div);
    if (got + got / 50 < *baud || *baud + *baud / 50 < got) *baud = got;   /* over 2% off: say so */
}

static void pl_set_mctrl(uart_port_t *p, uint32_t m)
{
    uint64_t f = spin_lock_irq(&p->tx_lock);
    CR = (CR & ~(uint32_t)(CR_DTR | CR_RTS | CR_LBE)) | (m & TIOCM_DTR ? CR_DTR : 0) | (m & TIOCM_RTS ? CR_RTS : 0) |
         (m & TIOCM_LOOP ? CR_LBE : 0);
    spin_unlock_irq(&p->tx_lock, f);
}

static uint32_t pl_get_mctrl(uart_port_t *p)
{
    (void)p;
    uint32_t r = FR;
    return (r & FR_CTS ? TIOCM_CTS : 0) | (r & FR_DSR ? TIOCM_DSR : 0) | (r & FR_DCD ? TIOCM_CAR : 0) | (r & FR_RI ? TIOCM_RNG : 0);
}

static void pl_set_break(uart_port_t *p, int on)
{
    uint64_t f = spin_lock_irq(&p->tx_lock);
    LCR_H = on ? LCR_H | LCR_BRK : LCR_H & ~(uint32_t)LCR_BRK;
    spin_unlock_irq(&p->tx_lock, f);
}

static void pl_tx_start(uart_port_t *p)
{
    uint8_t c;
    while (uart_tx_next(p, &c)) uart_putc((char)c);
}

static int pl_tx_idle(uart_port_t *p) { (void)p; return !(FR & FR_BUSY); }

static const uart_ops_t pl_ops = {
    .start = pl_start, .stop = pl_stop, .set_line = pl_set_line, .set_mctrl = pl_set_mctrl,
    .get_mctrl = pl_get_mctrl, .set_break = pl_set_break, .tx_start = pl_tx_start, .tx_idle = pl_tx_idle,
};
static uart_port_t port0 = {
    .prefix = "ttyAMA", .index = 0, .console = 1, .major = 204, .minor = 64, .ops = &pl_ops, .driver = "ttyAMA",
    .type = 32 /* PORT_AMBA */, .fifo = 16, .boot_baud = BOOT_BAUD, UART_PORT_LOCKS
};

void pl011_register(void)
{
    driver_register(&pl011_driver);
    if (!uart_base) return;
    /* boards clock it differently (24 MHz, 48 MHz): the divisor the firmware left
     * for 115200 tells which. QEMU leaves none; its clock is 24 MHz. */
    uint32_t div = IBRD * 64 + FBRD;
    clk = div >= 64 ? (uint32_t)((uint64_t)div * BOOT_BAUD / 4) : 24000000;
    port0.base = uart_base;
    port0.clock = clk / 16;
    serial_port_add(&port0);
}

static void pl011_irq_handler(void)
{
    uint64_t rf;
    ICR = RXI | RTI;
    if (!serial_rx_begin(&port0, &rf))   /* the holder empties the FIFO */
        return;
    while (!(FR & RXFE)) {
        uint32_t d = DR;
        serial_rx(&port0, (uint8_t)d, d & DR_BE ? UART_BREAK : d & DR_FE ? UART_FRAME : d & DR_PE ? UART_PARITY : 0);
    }
    serial_rx_end(&port0, rf);
}

void pl011_irq_init(void)
{
    if (!uart_base) return;
    ICR = 0x7FF;
    IMSC |= RXI | RTI;
    port0.irq = PL011_IRQ;
    irq_register(PL011_IRQ, pl011_irq_handler, "uart-pl011");
    irqchip_enable_irq(PL011_IRQ);
}