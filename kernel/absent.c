/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a configuration can leave out (Kconfig, "Optional parts"). Without the
 * part its sources leave the build (Makefile, OPT_*), and what the rest of the
 * kernel calls of it comes from here: nothing to start, no such file, no such
 * system call. With the part, its own definition takes the place of the weak
 * one. So no caller asks whether a part is there. */
#include <drivers/usb/ehci_route.h>
#include <drivers/usb/uhci.h>
#include <kernel/binfmt_misc.h>
#include <kernel/block.h>
#include <kernel/board.h>
#include <kernel/claim.h>
#include <kernel/errno.h>
#include <kernel/ikconfig.h>
#include <kernel/init.h>
#include <kernel/input_dev.h>
#include <kernel/io_uring.h>
#include <kernel/kexec.h>
#include <kernel/landlock.h>
#include <kernel/mm/swap.h>
#include <kernel/net/genetlink.h>
#include <kernel/net/nat.h>
#include <kernel/net/netconsole.h>
#include <kernel/net/netfilter.h>
#include <kernel/net/udp.h>
#include <kernel/net/wifi.h>
#include <kernel/power_supply.h>
#include <kernel/proc.h>
#include <kernel/scsi.h>
#include <kernel/sleep.h>
#include <kernel/sound.h>
#include <kernel/sysrq.h>
#include <kernel/tty/splash.h>
#include <kernel/vfs.h>

#define WEAK __attribute__((weak))

/* USB */
WEAK void xhci_init(void) {}
WEAK void xhci_stop(void) {}
WEAK void backlight_power(int on) { (void)on; }
WEAK void uhci_init(void) {}
WEAK void ehci_route_init(void) {}

/* DRM */
WEAK void drm_init(void) {}
WEAK vfs_inode_t *drm_sysfs_root(const char *where) { (void)where; return NULL; }
WEAK int drm_sysfs_pci_bdf(void)  { return -1; }
WEAK int drm_sysfs_platform(void) { return 0; }

/* WLAN */
WEAK void rtw8723_init(void) {}
WEAK void mt7922_init(void) {}
WEAK void wifi_hwsim_init(void) {}
WEAK void wifi_moved(struct netdev *d) { (void)d; }
WEAK wiphy_t *wiphy_get(int idx) { (void)idx; return NULL; }
WEAK void genl_request(struct socket *s, const genl_nlhdr_t *h, const uint8_t *body, uint32_t blen)
{
	(void)s; (void)h; (void)body; (void)blen;
}
WEAK void genl_port_gone(const struct socket *s) { (void)s; }

/* SOUND */
WEAK void hda_init(void) {}

/* LAPTOP: the embedded controller, battery, lid, fan */
WEAK void casper_ec_init(void) {}
WEAK void ec_keys_init(void) {}
WEAK void thermal_guard_init(void) {}
WEAK int  power_supply_get(int idx, ps_t *out) { (void)idx; (void)out; return -1; }
WEAK int  power_lid_get(void) { return -1; }
WEAK void power_supply_init(void) {}
WEAK vfs_inode_t *thermal_sysfs_file(void)   { return NULL; }
WEAK vfs_inode_t *casper_ec_sysfs_file(void) { return NULL; }

/* BINFMT_MISC */
WEAK int binfmt_misc_active;
WEAK int binfmt_misc_find(const char *head, const char *path, binfmt_misc_t *u) { (void)head; (void)path; (void)u; return 0; }
WEAK void binfmt_misc_register(void) {}

/* FS_NTFS */
WEAK void ntfs_register(void) {}
WEAK void fuse_register(void) {}

/* RESCUE. A restart asked with SysRq must still happen; nothing syncs first. */
WEAK void rescue_init(void) {}
WEAK void rescue_deadline(int off, unsigned seconds) { (void)off; (void)seconds; }
WEAK void emergency_act(int act, unsigned grace_s)
{
	(void)grace_s;
	if (act == EMERG_REBOOT) board_reset();
	if (act == EMERG_POWEROFF) board_poweroff();
}
WEAK int rescue_udp_rx(netdev_t *dev, uint32_t src_ip, uint16_t src_port, const uint8_t *data, uint16_t len)
{
	(void)dev; (void)src_ip; (void)src_port; (void)data; (void)len;
	return 0;
}

/* CLAIM */
WEAK void claim_init(void) {}
WEAK int  claim_report(kout_t *o, int json) { (void)o; (void)json; return 0; }
WEAK int  claim_reboot_check(process_t *caller) { (void)caller; return 0; }

/* IO_URING */
WEAK long io_uring_setup(uint32_t entries, struct io_uring_params *params) { (void)entries; (void)params; return -ENOSYS; }
WEAK long io_uring_enter(int fd, uint32_t to_submit, uint32_t min_complete, uint32_t flags, const void *argp, size_t argsz)
{
	(void)fd; (void)to_submit; (void)min_complete; (void)flags; (void)argp; (void)argsz;
	return -ENOSYS;
}
WEAK long io_uring_register(int fd, unsigned int opcode, void *arg, unsigned int nr_args)
{
	(void)fd; (void)opcode; (void)arg; (void)nr_args;
	return -ENOSYS;
}

/* NETFILTER: no rule can be set, and whoever sets one is told so */
WEAK int nf_active;
WEAK int nf_filter(const nf_pkt_t *p) { (void)p; return NF_ACCEPT; }
WEAK int nf_ctl_set(const char *line, size_t len) { (void)line; (void)len; return -ENOPROTOOPT; }
WEAK int nf_ctl_dump(char *buf, size_t cap) { (void)buf; (void)cap; return -ENOPROTOOPT; }
WEAK int nat_ctl_line(const char *line, size_t len) { (void)line; (void)len; return -ENOPROTOOPT; }
WEAK int nat_ctl(netdev_t *dev, int on) { (void)dev; return on ? -ENOPROTOOPT : 0; }
WEAK int nat_out(netdev_t *out, skb_t *skb) { (void)out; (void)skb; return 0; }
WEAK int nat_in(netdev_t *dev, skb_t *skb) { (void)dev; (void)skb; return 0; }

/* NETCONSOLE */
WEAK void netconsole_attach(struct netdev *dev) { (void)dev; }
WEAK void netconsole_putc(char c, int panic) { (void)c; (void)panic; }
WEAK void netconsole_flush(int panic) { (void)panic; }
WEAK int  netconsole_configure(const char *opt) { (void)opt; return -ENODEV; }
WEAK int  netconsole_show(char *out, int sz) { (void)sz; out[0] = '\0'; return 0; }

/* COREDUMP */
WEAK char core_pattern[128] = "core";
WEAK int  suid_dumpable;
WEAK int  coredump(process_t *p, int sig, arch_context_t *ctx) { (void)p; (void)sig; (void)ctx; return 0; }

/* SUSPEND (its processor side: arch/x86_64/absent.c) */
WEAK struct vfs_inode *power_sysfs_root(void) { return NULL; }
WEAK void rtc_class_init(void) {}
WEAK void pm_register(pm_ops_t *ops) { (void)ops; }

/* BLK_DEV_LOOP */
WEAK void loop_init(void) {}
WEAK int  loop_attr(block_device_t *dev, int which, char *buf, size_t cap) { (void)dev; (void)which; (void)buf; (void)cap; return -1; }

/* ZRAM */
WEAK void     zram_init(void) {}
WEAK int      zram_owns(struct block_device *dev) { (void)dev; return 0; }
WEAK void     zram_discard(struct block_device *dev, uint64_t lba) { (void)dev; (void)lba; }
WEAK int      zram_set_disksize(uint64_t bytes) { (void)bytes; return -ENODEV; }
WEAK uint64_t zram_disksize(void) { return 0; }
WEAK void     zram_mm_stat(uint64_t v[8]) { for (int i = 0; i < 8; i++) v[i] = 0; }
WEAK int      zram_algo_show(char *buf, int cap) { (void)buf; (void)cap; return 0; }
WEAK int      zram_algo_set(const char *name, size_t n) { (void)name; (void)n; return -ENODEV; }

/* BLK_DEV_NVME, ATA, SCSI_SG */
WEAK void nvme_init(void) {}
WEAK void ahci_init(void) {}
WEAK void ata_init(void) {}
WEAK int  scsi_block_ioctl(struct block_device *bd, int write_open, uint32_t cmd, uint64_t arg)
{
	(void)bd; (void)write_open; (void)cmd; (void)arg;
	return -ENOTTY;
}
WEAK void scsi_bsg_register(struct block_device *bd) { (void)bd; }

/* E1000, R8169 */
WEAK void e1000_init(void) {}
WEAK void rtl8168_init(void) {}

/* IWX */
WEAK void iwx_init(void) {}

/* I2C_TOUCHPAD */
WEAK void i2c_touchpad_init(void) {}
WEAK void acpi_battery_init(void) {}

/* BOOT_SPLASH */
WEAK int  splash_wanted(void) { return 0; }
WEAK void splash_init(fb_info_t *fb) { (void)fb; }
WEAK void splash_progress(int pct) { (void)pct; }
WEAK void splash_display_taken(void) {}
WEAK void splash_display_back(void) {}
WEAK void splash_error_line(void) {}
WEAK void splash_key_esc(void) {}
WEAK void splash_console_read(void) {}
WEAK void splash_panic(void) {}
WEAK long splash_ctl_write(const char *w, size_t n) { (void)w; (void)n; return -ENODEV; }
WEAK int  splash_ctl_read(char *buf, size_t cap) { (void)buf; (void)cap; return 0; }

/* INPUT_EVDEV: the console's keyboard works without it */
WEAK struct input_dev *input_dev_add(const input_dev_info_t *info) { (void)info; return NULL; }
WEAK void input_dev_report(struct input_dev *d, uint16_t type, uint16_t code, int32_t value) { (void)d; (void)type; (void)code; (void)value; }
WEAK void input_dev_sync(struct input_dev *d) { (void)d; }
WEAK void input_dev_gone(struct input_dev *d) { (void)d; }
WEAK int  input_dev_is_open(struct input_dev *d) { (void)d; return 0; }
WEAK int  input_dev_grabbed(struct input_dev *d) { (void)d; return 0; }
WEAK int  input_dev_key_held(struct input_dev *d, unsigned code) { (void)d; (void)code; return 0; }
WEAK void input_dev_rep(struct input_dev *d, int *delay, int *period) { (void)d; *delay = 250; *period = 33; }
WEAK void input_dev_set_leds(unsigned leds) { (void)leds; }
WEAK void input_dev_uevents_start(void) {}
WEAK int  input_dev_proc_devices(char *out, int cap) { (void)out; (void)cap; return 0; }
WEAK vfs_inode_t *input_sysfs_root(const char *which) { (void)which; return NULL; }
WEAK vfs_inode_t *input_sysfs_devchar_lookup(const char *name) { (void)name; return NULL; }
WEAK int input_sysfs_devchar_readdir(uint32_t idx, vfs_dirent_t *out) { (void)idx; (void)out; return -1; }
WEAK void uinput_init(void) {}

/* KEXEC */
WEAK long sys_kexec_load(unsigned long entry, unsigned long nr, const void *segs, unsigned long flags)
{
	(void)entry; (void)nr; (void)segs; (void)flags;
	return -ENOSYS;
}
WEAK long sys_kexec_file_load(int kernel_fd, int initrd_fd, unsigned long cmdline_len, const char *cmdline, unsigned long flags)
{
	(void)kernel_fd; (void)initrd_fd; (void)cmdline_len; (void)cmdline; (void)flags;
	return -ENOSYS;
}
WEAK int  arch_kexec_supported(void) { return 0; }
WEAK void kexec_quiesce_register(void (*fn)(void)) { (void)fn; }
WEAK void kexec_quiesce_run(void) {}
WEAK int  kexec_loaded(void)  { return 0; }
WEAK long kexec_execute(void) { return -ENOSYS; }
WEAK long kexec_prepare(void) { return -ENOSYS; }

/* SECURITY_LANDLOCK */
WEAK long sys_landlock(int which, long a0, long a1, long a2, long a3)
{
	(void)which; (void)a0; (void)a1; (void)a2; (void)a3;
	return -ENOSYS;
}
WEAK void landlock_get(struct ll_layer *l) { (void)l; }
WEAK void landlock_put(struct ll_layer *l) { (void)l; }
WEAK int  landlock_denied(const struct ll_layer *d, const vfs_objid_t *lin, int n, uint64_t want)
{
	(void)d; (void)lin; (void)n; (void)want;
	return 0;
}
WEAK int  landlock_refer_denied(const struct ll_layer *d, const vfs_objid_t *src, int ns, const vfs_objid_t *dst, int nd)
{
	(void)d; (void)src; (void)ns; (void)dst; (void)nd;
	return 0;
}
