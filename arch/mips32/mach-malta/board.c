/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* QEMU's MIPS Malta: 24Kc, RAM from 0, a 16550 at ISA port 0x3f8 through the
 * I/O window at physical 0x18000000. YAMON hands over argc/argv/envp: the
 * command line (with QEMU's rd_start/rd_size for -initrd) and memsize. */
#include <drivers/serial/uart.h>
#include "../../../drivers/serial/uart16550/uart16550.h"
#include <drivers/irqchip/irqchip.h>
#include <drivers/irqchip/mips_cpu.h>
#include <kernel/board.h>
#include <kernel/irq.h>
#include <kernel/tick.h>
#include <kernel/cmdline.h>
#include <kernel/init.h>
#include <kernel/lib/string.h>
#include <asm/io.h>
#include <asm/mmu.h>
#include <asm/cpu.h>

uintptr_t mips_io_port_base;
uint64_t _dtb_ptr;                  /* no device tree on Malta */

static board_config_t config = {
	.name     = "MIPS Malta (QEMU)",
	.mem_base = 0,
	.mem_size = 64 * 1024 * 1024,
};

static char cmdline[512];

static unsigned long parse_num(const char *s)
{
	unsigned long v = 0;
	int base = 10;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
	for (; *s; s++) {
		int d = (*s >= '0' && *s <= '9') ? *s - '0' :
		        (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 :
		        (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
		if (d < 0 || d >= base) break;
		v = v * (unsigned long)base + (unsigned long)d;
	}
	return v;
}

/* one word of the command line: rd_start/rd_size are QEMU's -initrd (a kseg0
 * address and a size); everything else is the kernel's */
static size_t take_word(const char *w, size_t l, size_t n)
{
	char t[32];
	if (l < sizeof t) {
		memcpy(t, w, l); t[l] = 0;
		if (!strncmp(t, "rd_start=", 9)) { boot_initrd_start = VIRT_TO_PHYS(parse_num(t + 9)); return n; }
		if (!strncmp(t, "rd_size=", 8))  { boot_initrd_size = parse_num(t + 8); return n; }
	}
	if (n + l + 2 >= sizeof cmdline) return n;
	if (n) cmdline[n++] = ' ';
	memcpy(cmdline + n, w, l);
	return n + l;
}

/* YAMON: a0 = argc, a1 = argv[] (QEMU puts the whole command line in argv[1]),
 * a2 = envp[] as name, value pairs */
static void yamon_args(void)
{
	int argc = (int)mips_boot_args[0];
	char **argv = (char **)(uintptr_t)mips_boot_args[1];
	char **envp = (char **)(uintptr_t)mips_boot_args[2];
	size_t n = 0;
	for (int i = 1; argv && i < argc && argv[i]; i++)
		for (const char *a = argv[i]; *a; ) {
			while (*a == ' ') a++;
			const char *w = a;
			while (*a && *a != ' ') a++;
			if (a > w) n = take_word(w, (size_t)(a - w), n);
		}
	cmdline[n] = 0;
	for (int i = 0; envp && envp[i] && envp[i + 1]; i += 2)
		if (!strcmp(envp[i], "memsize")) config.mem_size = parse_num(envp[i + 1]);
	cmdline_init(cmdline);
}

void board_early_init(void)
{
	mips_io_port_base = 0xB8000000u;    /* kseg1 view of the I/O window */
	mips_count_hz = 100000000u;         /* QEMU: Count at 100 MHz */
	uart_init();
	yamon_args();
}

int board_fb_alloc(fb_info_t *out) { (void)out; return -1; }

/* no UART interrupt routed yet (it sits behind the i8259): poll it each tick */
static void uart_poll(void) { uart16550_poll(); }

void board_irq_init(void)
{
	mips_timer_init(TIMER_HZ);
	tick_register(uart_poll);
}

void board_secondary_irq_init(void) { }

void board_drivers_register(void) { uart16550_register(); }

board_config_t *board_get_config(void) { return &config; }

void board_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
	uint64_t sz = config.mem_size;
	if (sz > ARCH_DIRECT_MAP_MAX) sz = ARCH_DIRECT_MAP_MAX;   /* kseg0's reach */
	if (sz > 256u << 20) sz = 256u << 20;                     /* Malta's low RAM window */
	cb(0, sz, ud);
}

/* the vectors and what loaders keep low: the first MB */
void board_get_reserved(uint64_t *base, uint32_t *size) { *base = 0; *size = 0; }

/* Malta: 0x42 to the board reset register resets the system */
void board_reset(void)
{
	*(volatile uint32_t *)0xBF000500u = 0x42;
	for (;;) ;
}

void board_poweroff(void) { board_reset(); }

int64_t arch_rtc_read(void) { return 0; }
void arch_rtc_write(int64_t epoch) { (void)epoch; }
