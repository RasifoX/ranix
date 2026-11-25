/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Broadcom BCM63168 (BCM63268 family; the ZTE H168N modem): BMIPS4350 at
 * 400 MHz, 64 MB DDR2 from 0, peripherals at 0x10000000. Started from RAM by
 * a serial loader entered from the board's CFE, with
 *   a0 = initramfs (kseg0), a1 = its size, a2 = command line, a3 = 'RNXB'.
 * Register addresses checked on the board itself (chip id 0x631680c0). */
#include <drivers/serial/uart.h>
#include <drivers/serial/bcm63xx_uart.h>
#include <drivers/irqchip/irqchip.h>
#include <drivers/irqchip/mips_cpu.h>
#include <kernel/board.h>
#include <kernel/irq.h>
#include <kernel/tick.h>
#include <kernel/watchdog.h>
#include <kernel/cmdline.h>
#include <kernel/init.h>
#include <kernel/lib/string.h>
#include <asm/io.h>
#include <asm/mmu.h>
#include <asm/cpu.h>

#define PERIPH      0xB0000000u          /* kseg1 view of 0x10000000 */
#define UART0       (PERIPH + 0x180)
#define WDT_TIMEOUT (*(volatile uint32_t *)(PERIPH + 0x9c))   /* 50 MHz ticks */
#define WDT_CMD     (*(volatile uint32_t *)(PERIPH + 0xa0))
#define BOOT_MAGIC  0x524E5842u          /* "RNXB" */

uintptr_t mips_io_port_base;             /* no ISA window on this SoC */
uint64_t _dtb_ptr;

static board_config_t config = {
	.name     = "Broadcom BCM63168",
	.mem_base = 0,
	.mem_size = 64 * 1024 * 1024,
};

static char cmdline[256];

void board_early_init(void)
{
	mips_count_hz = 200000000u;          /* Count: half the 400 MHz pipeline */
	bcm63xx_uart_setup(UART0);
	if (mips_boot_args[3] == BOOT_MAGIC) {
		if (mips_boot_args[0] && mips_boot_args[1]) {
			boot_initrd_start = VIRT_TO_PHYS(mips_boot_args[0]);
			boot_initrd_size = mips_boot_args[1];
		}
		const char *c = (const char *)(uintptr_t)mips_boot_args[2];
		if (c) {
			size_t i = 0;
			while (c[i] && i < sizeof cmdline - 1) { cmdline[i] = c[i]; i++; }
			cmdline[i] = 0;
		}
	}
	cmdline_init(cmdline);
}

int board_fb_alloc(fb_info_t *out) { (void)out; return -1; }

/* The SoC's watchdog, 50 MHz ticks in 32 bits (85 s at most). The loader leaves
 * it running; the tick pets it only until wdog_core takes it over at boot
 * (drivers/watchdog/wdog_core.c), which pets only while the CPU still runs its
 * threads. Petted from the tick alone, a kernel loop with IRQs on kept the modem
 * hung for good (11-26, a test sweep). */
static volatile int wdt_policy;   /* wdog_core owns it: no more pets from the tick */

static void wdt_load(unsigned secs)
{
	WDT_TIMEOUT = secs * 50000000u;
	WDT_CMD = 0xff00;
	WDT_CMD = 0x00ff;
}

static void wdt_pet(void)
{
	static unsigned n;
	if (wdt_policy || n++ % 100) return;
	wdt_load(30);
}

static unsigned wdt_secs = 30;
static int  wdt_start(unsigned secs)    { wdt_secs = secs; wdt_policy = 1; wdt_load(secs); return 0; }
static void wdt_hw_pet(void)            { wdt_load(wdt_secs); }
static void wdt_halt(void)              { WDT_CMD = 0xee00; WDT_CMD = 0x00ee; }
static void wdt_set(unsigned secs)      { wdt_secs = secs; wdt_load(secs); }

static const wdog_hw_t bcm_wdt = {
	.name = "bcm63xx", .max_secs = 85, .default_secs = 30,
	.start = wdt_start, .pet = wdt_hw_pet, .halt = wdt_halt, .set_secs = wdt_set,
};

const wdog_hw_t *board_watchdog(int asked) { (void)asked; return &bcm_wdt; }   /* running already */

void board_irq_init(void)
{
	mips_timer_init(TIMER_HZ);
	tick_register(bcm63xx_uart_poll);    /* the UART's interrupt sits behind the SoC's controller */
	tick_register(wdt_pet);
}

void board_secondary_irq_init(void) { }

void bcm63xx_enetsw_init(void);

void board_drivers_register(void)
{
	bcm63xx_uart_register();
	bcm63xx_enetsw_init();
}

board_config_t *board_get_config(void) { return &config; }

void board_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
	cb(0, config.mem_size, ud);
}

void board_get_reserved(uint64_t *base, uint32_t *size) { *base = 0; *size = 0; }

/* the watchdog with a 1 ms timeout and no tick left to feed it: the SoC resets */
void board_reset(void)
{
	irq_disable();                       /* the tick would re-arm it for 30 s */
	WDT_TIMEOUT = 50000;                 /* 1 ms */
	WDT_CMD = 0xff00;
	WDT_CMD = 0x00ff;
	for (;;) ;
}

void board_poweroff(void) { board_reset(); }

int64_t arch_rtc_read(void) { return 0; }
void arch_rtc_write(int64_t epoch) { (void)epoch; }

/* /dev/mem: the peripheral registers (0x10000000..0x1fffffff, kseg1's view),
 * nothing else; RAM is refused before this is asked */
int arch_devmem_allowed(uint64_t pa)
{
	return pa >= 0x10000000u && pa < 0x20000000u;
}
