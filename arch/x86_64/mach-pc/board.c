/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/time.h>
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <drivers/usb/ehci_route.h>
#include <drivers/usb/uhci.h>
#include <drivers/serial/uart16550/uart16550.h>
#include <drivers/irqchip/pic8259/pic8259.h>
#include <drivers/irqchip/pit/pit.h>
#include <asm/bootinfo.h>
#include <asm/gdt.h>
#include <asm/idt.h>
#include <kernel/board.h>
#include <kernel/mm/bootmem.h>
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <kernel/irq.h>
#include <kernel/lib/string.h>
#include <kernel/pstore.h>
#include <kernel/watchdog.h>
#include <kernel/init.h>
#include <kernel/config.h>
#include <asm/cpu.h>
#include <asm/kvm.h>
#include <kernel/sound.h>

uint64_t _dtb_ptr;                  /* no device tree on a PC */

static board_config_t config = {
	.name     = "x86 PC",
	.uart_base = 0x3F8,
	.mem_base  = 0,
	.mem_size  = 128UL * 1024 * 1024,
	.fb_width  = 0,
	.fb_height = 0,
};

void board_early_init(void)
{
	uart16550_init();
	if (_pvh_info) pvh_parse(_pvh_info, &config.mem_size);
	else multiboot2_parse(_mb2_info, &config.mem_size);
}


int board_fb_alloc(fb_info_t *out)
{
	return mb2_get_fb(out);
}

#include <drivers/input/ps2.h>

void board_irq_init(void)
{
	gdt_init(0);
	idt_init();
	pic8259_init();
	irq_register(0x20, pit_handler, "timer");
	pit_init(TIMER_HZ);
	lapic_bsp_tick_takeover();
	ps2_kbd_init();
	uart16550_irq_init();
}

void board_secondary_irq_init(void)
{
	/* x86_64: PIT IRQ0 is broadcast via PIC to all CPUs.
	 * Secondary CPUs only need to load GDT/IDT (done in arch_secondary_init). */
}


#include <drivers/block/sdcard.h>
#include <drivers/platform/casper_power.h>
#include <drivers/gpu/nvidia/nv_probe.h>
#include <drivers/gpu/nvidia/nv_rm.h>
#include <kernel/sleep.h>

void ata_init(void);

/* Each driver's start, timed as Linux's initcall_debug: with
 * ranix.initcall_debug on the command line every one is logged with how long
 * it took, so a boot that waits shows where. */
static int initcall_debug = -1;
static void initcall(const char *name, void (*fn)(void))
{
	if (initcall_debug < 0) initcall_debug = cmdline_has("ranix.initcall_debug");
	uint64_t t0 = initcall_debug ? mono_ns() : 0;
	fn();
	if (initcall_debug)
		kprintf(KERN_INFO "initcall %s returned after %lu usecs\n", name,
		        (unsigned long)((mono_ns() - t0) / 1000));
}
#define INITCALL(fn) initcall(#fn, fn)

void board_drivers_register(void)
{
	INITCALL(uart16550_register);
	INITCALL(pit_register);
	INITCALL(virtio_blk_init);
	INITCALL(ahci_init);
	INITCALL(ata_init);            /* IDE-mode controllers (ICH/PIIX), read-only */
	INITCALL(xhci_init);
	INITCALL(ehci_route_init);     /* EHCI ports to the companions, before they are probed */
	INITCALL(uhci_init);           /* USB 1.1 keyboards and mice (ICH, PIIX, VIA) */
	INITCALL(nvme_init);
	INITCALL(virtio_net_pci_init);
	if (IS_ENABLED(CONFIG_DOMAIN)) { INITCALL(nic_init); INITCALL(disk_movable_init); }
	INITCALL(rtl8168_init);
	INITCALL(e1000_init);          /* Intel 8254x: QEMU's and VirtualBox's default NIC */
	INITCALL(hda_init);
	INITCALL(nv_probe_init);       /* NVIDIA GPU: identify, BARs, MSI vector; nothing more yet */
	INITCALL(nv_rm_init);          /* NVIDIA GPU: the core of its open modules (empty: nvidia.ko does this, docs/NVIDIA.md) */
	INITCALL(rtw8723_init);
	INITCALL(mt7922_init);         /* MediaTek MT7922 Wi-Fi (Nitro): registers only so far */
	INITCALL(iwx_init);            /* Intel AX211 Wi-Fi */
	INITCALL(i2c_touchpad_init);   /* HID over I2C on Intel LPSS: boards in its table */
	INITCALL(smbios_init);         /* /sys/class/dmi: the machine's maker and name */
	INITCALL(backlight_init);      /* the panel's brightness, on Intel graphics */
	INITCALL(casper_ec_init);      /* one laptop's EC: the one way into it */
	INITCALL(casper_power_init);   /* its adapter and battery (EC RAM); needs casper_ec_init */
	INITCALL(acpi_battery_init);   /* others', by ACPI methods: ranix.acpi_battery=1 */
	INITCALL(acpi_button_start);   /* power button; the SCI (ranix.sci=1) needs the EC's board known */
	INITCALL(arch_sleep_init);     /* suspend: what blocks S3, /proc/hwdiag power sleep */
	INITCALL(ec_keys_init);        /* its events (keys, power, lid); off unless asked for */
	INITCALL(kvm_init);            /* /dev/kvm when the CPU has VT-x with EPT */
}

board_config_t *board_get_config(void) { return &config; }

void board_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
    boot_ram_foreach(cb, ud);
}

/* Conventional memory, below the kernel: 572 KB, a lot on a machine with 8 MB.
 * Some BIOSes write into the first megabyte behind the system's back (Linux
 * leaves all of it alone), so only a machine under 64 MB uses it, and never the
 * first 64 KB: the interrupt table, the BIOS data area, the page an AP starts on
 * (smp.c) and the one a CPU wakes from S3 on (asm/sleep.h). */
static void low_ram(uint64_t b, uint64_t s, void *ud)
{
	uint64_t lo = b > 0x10000 ? b : 0x10000, hi = b + s < 0xA0000 ? b + s : 0xA0000;
	(void)ud;
	if (lo < hi) bootmem_add(lo, hi - lo);
}

void arch_bootmem_low(uint64_t ram)
{
	if (ram < 64ULL << 20) board_foreach_mem_region(low_ram, NULL);
}

/* /dev/mem on a PC, as Linux x86's devmem_is_allowed: the first megabyte (the
 * interrupt table, BIOS data area, VGA memory and ROMs) whatever it is, above
 * it anything that is not RAM (a PCI device's BARs); devfs checks the RAM. */
int arch_devmem_allowed(uint64_t pa)
{
    return pa < 0x100000 ? 2 : 1;
}

void board_get_reserved(uint64_t *base, uint32_t *size)
{
    boot_reserved_get(base, size);
}

static uint8_t inb_port(uint16_t port)
{
	uint8_t val;
	__asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
	return val;
}

static void outb_port(uint16_t port, uint8_t val)
{
	__asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}

void board_poweroff(void)
{
	watchdog_off();
	pstore_end(PSTORE_STATE_POWEROFF, NULL);
	/* QEMU isa-debug-exit (port 0x501, any value → QEMU exits with code 2*val+1) */
	__asm__ volatile("outb %0, %1" :: "a"((uint8_t)0x00), "Nd"((uint16_t)0x501));
	acpi_poweroff();
	/* QEMU ACPI shutdown PIIX4: PM1a_CNT at 0x604, SLP_EN|SLP_TYP_S5 */
	__asm__ volatile("outw %0, %1" :: "a"((uint16_t)0x2000), "Nd"((uint16_t)0x604));
	/* Older QEMU: port 0xb004 */
	__asm__ volatile("outw %0, %1" :: "a"((uint16_t)0x2000), "Nd"((uint16_t)0xb004));
	for (;;) __asm__ volatile("hlt");
}

#define KBC_STATUS     0x64
#define KBC_IBF        0x02
#define KBC_PULSE_RESET 0xFE
#define CF9_SYS_RST    0x02
#define CF9_RST_CPU    0x04

/* Long enough for a chipset reset to take effect. Port 0x80 writes take about
 * 1 us each and need no timer, which matters because the panic path has none. */
static void reset_settle(void)
{
	for (int i = 0; i < 200000; i++) outb_port(0x80, 0);
}

/* Warm: bit 3 (full reset) stays clear, so DRAM keeps its contents and the
 * persistent log survives. */
static void reset_cf9(void)
{
	uint8_t cf9 = inb_port(0xcf9) & ~(CF9_SYS_RST | CF9_RST_CPU);
	outb_port(0xcf9, cf9 | CF9_SYS_RST);
	for (volatile int i = 0; i < 100000; i++) __asm__ volatile("pause");
	outb_port(0xcf9, cf9 | CF9_SYS_RST | CF9_RST_CPU);
}

/* Pulse the reset line through the keyboard controller. A busy or absent
 * controller must not stop the sequence, so the wait is bounded. */
static void reset_kbc(void)
{
	for (int i = 0; i < 100000 && (inb_port(KBC_STATUS) & KBC_IBF); i++)
		__asm__ volatile("pause");
	outb_port(KBC_STATUS, KBC_PULSE_RESET);
}

static void reset_triple_fault(void)
{
	static const uint8_t null_idt[10] = {0};
	__asm__ volatile("cli; lidt %0; int3" :: "m"(null_idt) : "memory");
}

/* ranix.resetvia=cf9|kbc|acpi|triple forces one method, so each can be proven
 * alone; otherwise all run in turn. ACPI goes first: on the Casper Nirvana a CF9
 * reset left the machine dark until the power button, while the FADT reset
 * register rebooted it. Interrupts off: this also runs from panic. */
void board_reset(void)
{
	char via[8];
	const char *only = cmdline_get("ranix.resetvia", via, sizeof(via));

	__asm__ volatile("cli");
	watchdog_over_reset();
	pstore_end(PSTORE_STATE_REBOOT, NULL);
	__asm__ volatile("wbinvd");

	if (!only || strcmp(only, "acpi") == 0)   { acpi_reset(); reset_settle(); }
	if (!only || strcmp(only, "cf9") == 0)    { reset_cf9();  reset_settle(); }
	if (!only || strcmp(only, "kbc") == 0)    { reset_kbc();  reset_settle(); }
	if (!only || strcmp(only, "triple") == 0)   reset_triple_fault();
	for (;;) __asm__ volatile("hlt");
}
