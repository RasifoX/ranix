/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_INIT_H
#define KERNEL_INIT_H

/* Boot entry points that have no subsystem header of their own, called once
 * from kernel_main() (kernel/main.c) or the board code, and the values the boot
 * code hands over. Read top to bottom, this is what boot starts. */

#include <uapi/types.h>

extern char     __kernel_phys_end;               /* linker script */
/* the image's parts, physical (linker script): code from start, read-only data
 * from rodata to rodata_end, data to bss, bss to __kernel_phys_end */
extern char     __kernel_phys_start, __kernel_rodata_phys, __kernel_rodata_phys_end, __kernel_bss_phys;
extern uint64_t _dtb_ptr;                        /* boot.S: device tree from firmware */
extern uint64_t boot_initrd_start;               /* initramfs found by the boot code */
extern uint64_t boot_initrd_size;
extern int      boot_initrd_in_ram;              /* all of it lies in RAM the kernel owns (bootmem.c) */

void initrd_init(void);
void initrd_panic_note(void);                    /* the initramfs, in a line for the panic screen */
void fbdev_init(void);                           /* /dev/fb0 */
void drm_init(void);                             /* /dev/dri: KMS on the firmware's mode */
void thermal_guard_init(void);                   /* package temperature limit */
void casper_ec_init(void);                       /* Casper EC "OS present" flags, off by default */
void ec_keys_init(void);                         /* Fn keys that are EC events (x86, after casper_ec_init) */
void rescue_init(void);                          /* udp rescue channel + /dev/rescue */
void claim_init(void);                           /* /dev/claim: visible resource claims */
void pty_init(void);
/* kernel.pty.{max,nr}, for /proc/sys/kernel/pty (kernel/fs/pty.c) */
int  pty_sysctl_max(void);
int  pty_sysctl_nr(void);
int  pty_sysctl_set_max(int v);

/* platform drivers, started from board_drivers_register() */
void virtio_net_init(void);                      /* on a memory-mapped transport the device tree lists */
void virtio_net_pci_init(void);
void nic_init(void);                             /* drivers that can move out of the kernel (drivers/net/nic.c) */
void disk_movable_init(void);                    /* the same for disks (drivers/block/disk.c) */
void ahci_init(void);
void nvme_init(void);
void xhci_init(void);
void xhci_stop(void);
void rescue_deadline(int off, unsigned seconds);   /* whatever happens, a power-off or a reset by then (kernel/rescue.c) */
void machine_rest(void);           /* before a reset or a power-off (kernel/machine_rest.c) */
void rtl8168_init(void);
void e1000_init(void);
void rtw8723_init(void);
void mt7922_init(void);           /* MediaTek MT7922 Wi-Fi: probe and register bring-up */
void iwx_init(void);              /* Intel AX211 Wi-Fi */
void acpi_battery_init(void);     /* batteries by the firmware's ACPI methods, off by default (drivers/acpi) */
void smbios_read(uint64_t system_table, int bits);   /* before memory is given out; 0: a BIOS */
void smbios_init(void);            /* /sys/class/dmi/id (arch/x86_64/mach-pc/smbios.c) */
void backlight_init(void);         /* /sys/class/backlight on Intel graphics (drivers/video/backlight.c) */
void i2c_touchpad_init(void);     /* a HID over I2C touchpad on Intel LPSS (drivers/i2c) */
void bcmgenet_init(void);                        /* Pi 4 built-in gigabit ethernet */

#endif
