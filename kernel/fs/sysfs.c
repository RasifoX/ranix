/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── sysfs (/sys) ─────────────────────────────────────────────────────────────
 * A small read-only pseudo-filesystem mirroring the Linux /sys layout that
 * tooling looks for, built like procfs (dir inodes carry lookup/readdir iops,
 * file inodes carry a read fop). Currently exposes:
 *   /sys/kernel/{ostype,osrelease,hostname}
 *   /sys/class/net/<dev>/{address,mtu,operstate,...}   (one dir per registered netdev)
 *   /sys/class/power_supply/<name>/...              (kernel/power_supply.c)
 * Directory entries are generated on demand from the live netdev list, so lo
 * and eth0 appear automatically.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/ino.h>
#include <kernel/tty/serial_core.h>
#include <kernel/ksyms.h>
#include <kernel/vfs.h>
#include <kernel/poll.h>
#include <kernel/proc.h>
#include <kernel/input.h>
#include <kernel/tty/keyboard.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/sound.h>
#include <kernel/capabilities.h>
#include <kernel/hal.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/net/net.h>
#include <kernel/net/wifi.h>
#include <kernel/power_supply.h>
#include <kernel/block.h>
#include <kernel/pci.h>
#include <kernel/tty/tty_core.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/kexec.h>
#include <kernel/pstore.h>

#include <kernel/nsproxy.h>
#include <kernel/fs/devfs.h>
#include <kernel/smp.h>
#include <kernel/fb.h>
#include <input/ps2/synaptics.h>
#include <drivers/input/ps2.h>
#include <kernel/errno.h>
#include <kernel/mm/swap.h>
#include <kernel/sleep.h>
#include <kernel/uevent.h>
#include <kernel/device.h>
#include <kernel/module.h>

/* the PS/2 touchpad exists only on x86: weak, so NULL on arm */
#pragma weak ps2_aux_report
#pragma weak syn_option
#pragma weak syn_options
/* 0 for BIOS, 32 or 64 for UEFI of that word size: x86's multiboot2 knows, others say 0 */
#pragma weak firmware_booted_efi
int firmware_booted_efi(void);

enum { SF_OSTYPE = 1, SF_OSRELEASE, SF_HOSTNAME, SF_NET_ADDR, SF_NET_MTU, SF_NET_STATE,
       SF_BLK_SIZE, SF_BLK_STAT, SF_BLK_RO, SF_BLK_RO_DENIED, SF_BLK_ID, SF_BLK_DEV, SF_BLK_UEVENT, SF_BLK_PARTNO, SF_BLK_START, SF_BLK_IOFAIL, SF_CPU_ONLINE, SF_CPU_POSSIBLE,
       SF_CGROUP_CTRL, SF_CGROUP_PROCS, SF_THP_ENABLED,
       SF_PCI_VENDOR, SF_PCI_DEVICE, SF_PCI_CAPS, SF_PCI_CLASS, SF_PCI_REV, SF_PCI_SVENDOR, SF_PCI_SDEVICE,
       SF_PCI_CONFIG, SF_PCI_RESOURCE, SF_PCI_IRQ, SF_PCI_ENABLE, SF_PCI_BOOTVGA, SF_PCI_MODALIAS, SF_PCI_UEVENT,
       SF_NR_HUGEPAGES, SF_FREE_HUGEPAGES, SF_KEYMAP, SF_VOLUME, SF_TOUCHPAD, SF_BACKLIGHT, SF_CSTATE, SF_LID,
       SF_PSTORE_LOG, SF_PSTORE_INFO, SF_EFI_PLATSIZE,
       SF_NET_UEVENT, SF_NET_IFINDEX, SF_PHY_INDEX, SF_PHY_NAME, SF_PHY_ADDR, SF_UEVENT_SEQNUM, SF_KEXEC_LOADED, SF_MEMMAP_START, SF_MEMMAP_END, SF_MEMMAP_TYPE, SF_MODULE_STATE, SF_MODULE_REFS, SF_MODULE_SIZE, SF_TTY_DEV, SF_TTY_UEVENT, SF_TTY_ACTIVE,
       SF_BLKQ0 /* + BLKQ_*: a disk's queue/ files */,
       SF_LOOP0 = SF_BLKQ0 + 8 /* + LOOP_ATTR_*: the loop/ files */,
       SF_BLKATTR0 = SF_LOOP0 + 6 /* + an index in the driver's block_device_t.attrs */,
       SF_DISK0 = SF_BLKATTR0 + BLOCK_ATTR_MAX /* + an index in disk_nums: a whole disk's */,
       SF_NET_ATTR0 = SF_DISK0 + 5, SF_NET_ALEN = SF_NET_ATTR0, SF_NET_BCAST, SF_NET_CARRIER, SF_NET_ZERO, SF_NET_ZEROX,
       SF_NET_DUPLEX, SF_NET_SPEED, SF_NET_FLAGS, SF_NET_TXQLEN, SF_NET_TYPE, SF_NET_NAMEBY,
       SF_NET_STAT0 /* + a netstat_files index: the statistics/ files */ };
#define SF_LOOP_N 6   /* LOOP_ATTR_* count */
#define SF_BLKQ_N 8   /* queue/ files, in blkq_names order */
#define SF_DISK_N 5   /* disk_nums */

static int put_u64(char *o, uint64_t v)
{
	char t[20]; int i = 0, n = 0;
	if (v == 0) { o[0] = '0'; return 1; }
	while (v) { t[i++] = (char)('0' + v % 10); v /= 10; }
	while (i) o[n++] = t[--i];
	return n;
}

typedef struct { int type; int dev; } sysfs_priv_t;

/* No inode or entry made here has a number: INO_DIR_IOPS gives it one by its place
 * (ino.h), except the devices and modules that come and go. */

static vfs_iops_t sysfs_root_iops, sysfs_kernel_iops, sysfs_class_iops,
                  sysfs_net_iops, sysfs_netdev_iops, sysfs_block_iops,
                  sysfs_blockdev_iops, sysfs_devices_iops, sysfs_system_iops,
                  sysfs_cpu_iops, sysfs_fs_iops, sysfs_cgroup_iops, sysfs_bus_iops,
                  sysfs_pci_iops, sysfs_pcidev_iops, sysfs_pcidev_entry_iops,
                  sysfs_mm_iops, sysfs_thp_iops, sysfs_hugepages_iops,
                  sysfs_hugepages2m_iops, sysfs_pstore_iops, sysfs_loopdir_iops, sysfs_queuedir_iops,
                  sysfs_devroot_iops, sysfs_devblock_iops, sysfs_devchar_iops, sysfs_blkpath_iops, sysfs_vblock_iops, sysfs_netgrp_iops, sysfs_netstat_iops,
                  sysfs_attrdir_iops, sysfs_slaves_iops, sysfs_holders_iops,
                  sysfs_classblock_iops, sysfs_firmware_iops, sysfs_efi_iops, sysfs_empty_iops,
                  sysfs_module_iops,
                  sysfs_ttyclass_iops, sysfs_ttyhome_iops, sysfs_ttydev_iops,
                  sysfs_pcidrivers_iops, sysfs_pcidrv_iops, sysfs_pciroot_iops,
                  sysfs_phyclass_iops, sysfs_phyhome_iops, sysfs_phy_iops;
static vfs_fops_t sysfs_file_fops;
static int net_on_pci(int pci1);
static vfs_inode_t *blk_path_lookup(int pci1, const char *pre, int plen, const char *name);
static int blk_path_readdir(int pci1, const char *pre, int plen, uint32_t k, vfs_dirent_t *out);
static int sysfs_tty_fill(int type, int i, char *tmp);
static int memmap_fill(int type, int i, char *tmp);
static vfs_iops_t sysfs_memmap_iops, sysfs_mement_iops;
static const char *sysfs_tty_at(int i, unsigned *maj, unsigned *min);
#define SYSFS_SEEN ((void *)1)   /* vfs_file_t.priv of a sysfs file read since open */
static vfs_fops_t sysfs_dir_fops = { 0 };

static vfs_inode_t *sysfs_dir(vfs_iops_t *iops, int dev)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFDIR | 0555;
	in->nlink    = 2;
	in->refcount = 1;
	in->iops     = iops;
	in->fops     = &sysfs_dir_fops;
	in->no_cache = 1;   /* netdev list is dynamic */
	if (dev >= 0) {
		sysfs_priv_t *p = kmalloc(sizeof(*p));
		if (p) { p->type = 0; p->dev = dev; in->priv = p; }
	}
	return in;
}

/* the directory of something that comes and goes, born with that serial */
static vfs_inode_t *sysfs_born_dir(vfs_iops_t *iops, int dev, uint64_t born)
{
	vfs_inode_t *in = sysfs_dir(iops, dev);
	if (in) in->ino = ino_born(born, 0);
	return in;
}

static vfs_inode_t *sysfs_file(int type, int dev)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | 0444;
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = &sysfs_file_fops;
	sysfs_priv_t *p = kmalloc(sizeof(*p));
	if (!p) { kfree(in); return NULL; }
	p->type = type; p->dev = dev;
	in->priv = p;
	return in;
}

static int put_str(char *o, const char *s)
{
	int i = 0;
	while (s[i]) { o[i] = s[i]; i++; }
	return i;
}

static int put_mac(char *tmp, const uint8_t *mac)
{
	const char *h = "0123456789abcdef";
	int n = 0;
	for (int i = 0; i < 6; i++) {
		if (i) tmp[n++] = ':';
		tmp[n++] = h[mac[i] >> 4];
		tmp[n++] = h[mac[i] & 15];
	}
	tmp[n++] = '\n';
	return n;
}

/* /sys/class/ieee80211/phyN/{index,name,macaddress} */
static int sysfs_phy_fill(int type, int idx, char *tmp)
{
	wiphy_t *w = wiphy_get(idx);
	int n = 0;
	if (!w) return 0;
	if (type == SF_PHY_INDEX) { n = put_u64(tmp, (uint64_t)w->idx); tmp[n++] = '\n'; }
	if (type == SF_PHY_NAME)  { n = put_str(tmp, w->name); tmp[n++] = '\n'; }
	if (type == SF_PHY_ADDR)  n = put_mac(tmp, w->addr);
	return n;
}

/* statistics/: Linux's 24 names; at: the counter in netdev_t, 0 for what no
 * driver here counts */
#define NSTAT(n) { #n, __builtin_offsetof(netdev_t, n) }
static const struct { const char *name; size_t at; } netstat_files[] = {
	NSTAT(rx_packets), NSTAT(tx_packets), NSTAT(rx_bytes), NSTAT(tx_bytes), { "rx_errors", 0 }, { "tx_errors", 0 },
	NSTAT(rx_dropped), NSTAT(tx_dropped), { "multicast", 0 }, { "collisions", 0 }, { "rx_length_errors", 0 },
	{ "rx_over_errors", 0 }, { "rx_crc_errors", 0 }, { "rx_frame_errors", 0 }, { "rx_fifo_errors", 0 },
	{ "rx_missed_errors", 0 }, { "tx_aborted_errors", 0 }, { "tx_carrier_errors", 0 }, { "tx_fifo_errors", 0 },
	{ "tx_heartbeat_errors", 0 }, { "tx_window_errors", 0 }, { "rx_compressed", 0 }, { "tx_compressed", 0 },
	{ "rx_nohandler", 0 },
};
#undef NSTAT
#define NETSTAT_NFILES (sizeof(netstat_files) / sizeof(netstat_files[0]))

/* The plain attributes and the counters. As Linux: a device set down has no
 * carrier to tell (EINVAL), nor has one whose driver knows no speed or duplex. */
static int sysfs_net_attr(int type, const netdev_t *d, char *tmp)
{
	int n = 0, lo = netdev_is_loopback(d);
	switch (type) {
	case SF_NET_ALEN:    n = put_u64(tmp, sizeof(d->mac)); break;
	case SF_NET_BCAST:   n = put_str(tmp, lo ? "00:00:00:00:00:00" : "ff:ff:ff:ff:ff:ff"); break;
	case SF_NET_CARRIER:
		if (d->admin_down) return -EINVAL;
		n = put_u64(tmp, (uint64_t)netdev_usable(d));
		break;
	case SF_NET_ZERO:    n = put_str(tmp, "0"); break;
	case SF_NET_ZEROX:   n = put_str(tmp, "0x0"); break;
	case SF_NET_DUPLEX: case SF_NET_SPEED: return -EINVAL;
	case SF_NET_FLAGS:   /* IFF_UP, IFF_LOOPBACK or IFF_BROADCAST | IFF_MULTICAST: what root set, without the running state */
		n = put_str(tmp, lo ? d->admin_down ? "0x8" : "0x9" : d->admin_down ? "0x1002" : "0x1003");
		break;
	case SF_NET_TXQLEN:  n = put_str(tmp, "1000"); break;
	/* who chose the name: 4 user space, by a rename; 2 the kernel, and it is the
	 * same each time (lo); 1 the kernel, by the order the cards came up in */
	case SF_NET_NAMEBY:  n = put_u64(tmp, d->renamed ? 4 : lo ? 2 : 1); break;
	case SF_NET_TYPE:    n = put_str(tmp, lo ? "772" : "1"); break;   /* ARPHRD_LOOPBACK, ARPHRD_ETHER */
	default: {
		size_t at = netstat_files[type - SF_NET_STAT0].at;
		n = put_u64(tmp, at ? *(const volatile uint64_t *)((const char *)d + at) : 0);
	}
	}
	tmp[n++] = '\n';
	return n;
}

/* The keys of an interface's events and its uevent file, Linux's net class's */
static int sysfs_net_keys(const netdev_t *d, char *o)
{
	int n = 0;
	if (d->wif) n = put_str(o, "DEVTYPE=wlan\n");
	n += put_str(o + n, "INTERFACE="); n += put_str(o + n, d->name);
	n += put_str(o + n, "\nIFINDEX="); n += put_u64(o + n, (uint64_t)net_ifindex(d));
	o[n++] = '\n';
	return n;
}

/* /sys/class/net/<dev>/{address,mtu,operstate,...} */
static int sysfs_net_fill(int type, int dev, char *tmp)
{
	netdev_t *d = net_dev_by_index(current_net_ns(), dev);
	int n = 0;
	if (type >= SF_NET_ATTR0) return d ? sysfs_net_attr(type, d, tmp) : -ENODEV;
	switch (type) {
	case SF_NET_ADDR: {
		if (d) {
			const char *h = "0123456789abcdef";
			for (int i = 0; i < 6; i++) {
				if (i) tmp[n++] = ':';
				tmp[n++] = h[d->mac[i] >> 4];
				tmp[n++] = h[d->mac[i] & 15];
			}
			tmp[n++] = '\n';
		}
		break;
	}
	case SF_NET_MTU:
		if (d) { n = put_u64(tmp, netdev_mtu(d)); tmp[n++] = '\n'; }
		break;
	case SF_NET_IFINDEX:
		if (d) { n = put_u64(tmp, (uint64_t)net_ifindex(d)); tmp[n++] = '\n'; }
		break;
	case SF_NET_UEVENT:
		if (d) n = sysfs_net_keys(d, tmp);
		break;
	case SF_NET_STATE: {
		n = put_str(tmp, !d || !netdev_usable(d) ? "down\n" : netdev_operstate(d) == IF_OPER_UNKNOWN ? "unknown\n" :
			    netdev_operstate(d) == IF_OPER_DORMANT ? "dormant\n" : "up\n");
		break;
	}
	}
	return n;
}

static int put_hex(char *o, uint64_t v, int digits, int upper)
{
	const char *h = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	for (int k = digits - 1; k >= 0; k--) *o++ = h[(v >> (k * 4)) & 15];
	return digits;
}

/* "0x" and the value in its width, as Linux's PCI id files print it */
static int put_0x(char *o, uint64_t v, int digits)
{
	o[0] = '0'; o[1] = 'x';
	return 2 + put_hex(o + 2, v, digits, 0);
}

/* The rest of a PCI function's directory, as Linux's pci-sysfs.c fills it:
 * libpciaccess (Xorg's driver probe), pciutils and udev read these. config is
 * the first 64 bytes for anyone and all 256 for CAP_SYS_ADMIN, as on Linux
 * (the rest of a header can have read side effects); resource is one line per
 * region (BARs 0-5, ROM) with start, end and flags, sized at enumeration. */
static int sysfs_pci_more(int type, int bdf, char *tmp)
{
	uint8_t b = (uint8_t)((bdf >> 8) & 0xff), d = (uint8_t)((bdf >> 3) & 0x1f), f = (uint8_t)(bdf & 7);
	uint32_t id = pci_read32(b, d, f, 0x00), cls = pci_read32(b, d, f, 0x08) >> 8;
	uint32_t sub = pci_read32(b, d, f, 0x2c);
	uint8_t rev = (uint8_t)pci_read32(b, d, f, 0x08);
	int n = 0;
	switch (type) {
	case SF_PCI_CLASS:   n = put_0x(tmp, cls, 6); tmp[n++] = '\n'; break;
	case SF_PCI_REV:     n = put_0x(tmp, rev, 2); tmp[n++] = '\n'; break;
	case SF_PCI_SVENDOR: n = put_0x(tmp, sub & 0xffff, 4); tmp[n++] = '\n'; break;
	case SF_PCI_SDEVICE: n = put_0x(tmp, sub >> 16, 4); tmp[n++] = '\n'; break;
	case SF_PCI_IRQ:     n = put_u64(tmp, pci_read32(b, d, f, PCI_INT_LINE) & 0xff); tmp[n++] = '\n'; break;
	case SF_PCI_ENABLE:  n = put_str(tmp, (pci_read16(b, d, f, PCI_COMMAND) & (PCI_CMD_IO | PCI_CMD_MEM)) ? "1\n" : "0\n"); break;
	case SF_PCI_BOOTVGA: {
		uint8_t vb, vd, vf;   /* the first display on the bus: the one the firmware drew on */
		int first = pci_find_class(0x03, 0x00, 0x00, &vb, &vd, &vf) == 0 && vb == b && vd == d && vf == f;
		n = put_str(tmp, first ? "1\n" : "0\n");
		break;
	}
	case SF_PCI_CONFIG: {
		process_t *me = task_current();
		int len = capable_task(me, CAP_SYS_ADMIN) ? 256 : 64;
		for (int r = 0; r < len; r += 4) { uint32_t v = pci_read32(b, d, f, (uint8_t)r); memcpy(tmp + r, &v, 4); }
		n = len;
		break;
	}
	case SF_PCI_RESOURCE: {
		/* 13 lines for a device, 17 for a bridge: Linux's count with its SR-IOV
		 * and bridge-window slots, here always empty */
		int i = pci_func_index(b, d, f);
		int lines = ((pci_read32(b, d, f, 0x0C) >> 16) & 0x7F) == 1 ? 17 : 13;
		for (int r = 0; r < lines; r++) {
			uint64_t st = 0, sz = 0; uint32_t fl = 0;
			if (i >= 0 && r < PCI_NUM_RES) pci_func_resource(i, r, &st, &sz, &fl);
			n += put_0x(tmp + n, sz ? st : 0, 16); tmp[n++] = ' ';
			n += put_0x(tmp + n, sz ? st + sz - 1 : 0, 16); tmp[n++] = ' ';
			n += put_0x(tmp + n, sz ? fl : 0, 16); tmp[n++] = '\n';
		}
		break;
	}
	case SF_PCI_MODALIAS: case SF_PCI_UEVENT: {
		char *o = tmp;
		if (type == SF_PCI_UEVENT) {
			const char *drv = pci_func_driver(pci_func_index(b, d, f));
			if (drv) { n += put_str(o + n, "DRIVER="); n += put_str(o + n, drv); o[n++] = '\n'; }
			n += put_str(o + n, "PCI_CLASS="); n += put_hex(o + n, cls, 6, 1);
			n += put_str(o + n, "\nPCI_ID="); n += put_hex(o + n, id & 0xffff, 4, 1); o[n++] = ':';
			n += put_hex(o + n, id >> 16, 4, 1);
			n += put_str(o + n, "\nPCI_SUBSYS_ID="); n += put_hex(o + n, sub & 0xffff, 4, 1); o[n++] = ':';
			n += put_hex(o + n, sub >> 16, 4, 1);
			n += put_str(o + n, "\nPCI_SLOT_NAME=0000:"); n += put_hex(o + n, b, 2, 0); o[n++] = ':';
			n += put_hex(o + n, d, 2, 0); o[n++] = '.'; o[n++] = (char)('0' + f);
			n += put_str(o + n, "\nMODALIAS=");
		}
		n += put_str(o + n, "pci:v"); n += put_hex(o + n, id & 0xffff, 8, 1);
		n += put_str(o + n, "d"); n += put_hex(o + n, id >> 16, 8, 1);
		n += put_str(o + n, "sv"); n += put_hex(o + n, sub & 0xffff, 8, 1);
		n += put_str(o + n, "sd"); n += put_hex(o + n, sub >> 16, 8, 1);
		n += put_str(o + n, "bc"); n += put_hex(o + n, cls >> 16, 2, 1);
		n += put_str(o + n, "sc"); n += put_hex(o + n, (cls >> 8) & 0xff, 2, 1);
		n += put_str(o + n, "i"); n += put_hex(o + n, cls & 0xff, 2, 1);
		o[n++] = '\n';
		break;
	}
	}
	return n;
}

/* /sys/bus/pci/devices/<bdf>/{vendor,device,caps} */
static int sysfs_pci_fill(int type, int bdf, char *tmp)
{
	int n = 0;
	switch (type) {
	case SF_PCI_VENDOR:
	case SF_PCI_DEVICE: {
		uint16_t v = pci_read16((uint8_t)((bdf >> 8) & 0xff), (uint8_t)((bdf >> 3) & 0x1f),
		                        (uint8_t)(bdf & 7), type == SF_PCI_VENDOR ? PCI_VENDOR_ID : PCI_DEVICE_ID);
		const char *h = "0123456789abcdef";
		tmp[n++] = '0'; tmp[n++] = 'x';
		tmp[n++] = h[(v >> 12) & 15]; tmp[n++] = h[(v >> 8) & 15];
		tmp[n++] = h[(v >> 4) & 15];  tmp[n++] = h[v & 15];
		tmp[n++] = '\n';
		break;
	}
	case SF_PCI_CAPS: {
		uint8_t ids[32];
		int cnt = pci_cap_ids((uint8_t)((bdf >> 8) & 0xff), (uint8_t)((bdf >> 3) & 0x1f),
		                      (uint8_t)(bdf & 7), ids, 32);
		const char *h = "0123456789abcdef";
		for (int i = 0; i < cnt; i++) {
			if (i) tmp[n++] = ' ';
			tmp[n++] = h[(ids[i] >> 4) & 15];
			tmp[n++] = h[ids[i] & 15];
		}
		tmp[n++] = '\n';
		break;
	}
	}
	return n;
}

/* The previous boot's kernel log, up to half a megabyte: a page at a time. */
static ssize_t pstore_log_read(vfs_file_t *f, void *buf, size_t len)
{
	uint64_t ph = (uint64_t)buddy_alloc(0);
	if (!ph) return -ENOMEM;
	char *k = (char *)PHYS_TO_VIRT(ph);
	size_t done = 0;
	while (done < len) {
		size_t want = len - done < 4096 ? len - done : 4096;
		size_t got = pstore_prev_read((uint64_t)f->pos, k, want);
		if (!got) break;
		if (fop_copy_to((char *)buf + done, k, got) != 0) { buddy_free(ph, 0); return done ? (ssize_t)done : -EFAULT; }
		f->pos += (off_t)got;
		done += got;
	}
	buddy_free(ph, 0);
	return (ssize_t)done;
}

/* /sys/block/DISK/queue: what a disk takes per transfer, as Linux's
 * block/blk-sysfs.c gives it. The logical block is the device's (lba_size, 512
 * when unset); Ranix's drivers do not tell a larger physical block or a preferred
 * size, so those are the logical block and 0, as Linux says for such a device.
 * dma_alignment is Linux's default mask, 511: a buffer on a 512-byte boundary.
 * write_cache is what the driver said (block.h); no driver writes with FUA. */
static const char *const blkq_names[SF_BLKQ_N] = { "logical_block_size", "physical_block_size",
	"hw_sector_size", "minimum_io_size", "optimal_io_size", "dma_alignment", "write_cache", "fua" };
static int sysfs_blkq_fill(int which, int dev, char *tmp)
{
	block_device_t *b = block_device_get(dev);
	if (!b) return 0;
	if (which == 6) return put_str(tmp, b->cache == BLOCK_CACHE_BACK ? "write back\n" : "write through\n");
	uint64_t lb = b->lba_size ? b->lba_size : 512;
	uint64_t v = which == 4 || which == 7 ? 0 : which == 5 ? 511 : lb;
	int n = put_u64(tmp, v);
	tmp[n++] = '\n';
	return n;
}

/* What a whole disk says about how it may be used, one number a file. libblkid
 * reads ext_range before it looks into a disk and leaves out one that has none:
 * "mount UUID=" and findfs then find a disk only by udev's link, which is not
 * there yet when a boot remounts its root. range counts the device numbers after
 * the disk's own that are kept for its partitions: none here, as for NVMe on Linux. */
#define DISK_MAX_PARTS 256
static uint64_t disk_range(const block_device_t *b)     { (void)b; return 0; }
static uint64_t disk_ext_range(const block_device_t *b) { return b->no_part ? 1 : DISK_MAX_PARTS; }
static uint64_t disk_partscan(const block_device_t *b)  { return !b->no_part && !b->no_scan; }
static uint64_t disk_removable(const block_device_t *b) { return b->removable; }
static uint64_t disk_seq(const block_device_t *b)       { return __atomic_load_n(&b->diskseq, __ATOMIC_RELAXED); }
static const struct { const char *name; uint64_t (*get)(const block_device_t *); } disk_nums[SF_DISK_N] = {
	{ "range", disk_range }, { "ext_range", disk_ext_range }, { "partscan", disk_partscan },
	{ "removable", disk_removable }, { "diskseq", disk_seq },
};
static int disk_num_of(const char *name)
{
	for (int i = 0; i < SF_DISK_N; i++) if (strcmp(name, disk_nums[i].name) == 0) return i;
	return -1;
}

/* A block device's uevent keys, as its uevent file shows them: the numbers,
 * the /dev name, disk or partition (with its number), and which disk stands
 * behind the name (diskseq). Under 128 bytes. */
static int blk_uevent_env(const block_device_t *b, char *tmp)
{
	int n = 0;
	if (b->devno) {
		n = put_str(tmp, "MAJOR="); n += put_u64(tmp + n, b->devno >> 8);
		n += put_str(tmp + n, "\nMINOR="); n += put_u64(tmp + n, b->devno & 0xff);
		tmp[n++] = '\n';
	}
	n += put_str(tmp + n, "DEVNAME="); n += put_str(tmp + n, b->name);
	n += put_str(tmp + n, b->parent ? "\nDEVTYPE=partition\nDISKSEQ=" : "\nDEVTYPE=disk\nDISKSEQ=");
	n += put_u64(tmp + n, disk_seq(b->parent ? b->parent : b));
	if (b->parent) { n += put_str(tmp + n, "\nPARTN="); n += put_u64(tmp + n, (uint64_t)b->part_no); }
	tmp[n++] = '\n';
	return n;
}

/* The device's directory below /sys, as Linux places it: below the device its
 * driver says it sits on (the PCI function, then the driver's own directories:
 * ".../0000:00:17.0/ata1/host0/target0:0:0/0:0:0:0/block/sda"), else
 * /devices/virtual/block/NAME; a partition inside its disk's. This is the
 * DEVPATH its events carry, and where /sys/block/NAME, /sys/class/block/NAME
 * and /sys/dev/block/MAJ:MIN lead. Length, or -1 when it does not fit in cap. */
static int blk_home(const block_device_t *b, char *o, int cap)
{
	int n;
	if (b->parent) {
		n = blk_home(b->parent, o, cap - 34);
		if (n < 0) return -1;
		o[n++] = '/';
	} else if (b->sysfs_pci) {
		n = sysfs_pci_devpath(b->sysfs_pci - 1, o, cap - 34 - (int)sizeof b->sysfs_dir);
		if (n < 0) return -1;
		if (b->sysfs_dir[0]) { o[n++] = '/'; n += put_str(o + n, b->sysfs_dir); }
		o[n++] = '/';
	} else {
		if (cap < 24 + 34) return -1;
		n = put_str(o, "/devices/virtual/block/");
	}
	n += put_str(o + n, b->name);
	o[n] = '\0';
	return n;
}

/* A network interface's directory: ADDR/net/NAME below its PCI function, else
 * /devices/virtual/net/NAME (lo, tunnels, bridges) */
static int net_home(const netdev_t *d, char *o, int cap)
{
	int n;
	if (d->sysfs_pci) {
		n = sysfs_pci_devpath(d->sysfs_pci - 1, o, cap - 5 - IFNAMSIZ);
		if (n < 0) return -1;
		n += put_str(o + n, "/net/");
	} else {
		if (cap < 22 + 16) return -1;
		n = put_str(o, "/devices/virtual/net/");
	}
	n += put_str(o + n, d->name);
	o[n] = '\0';
	return n;
}

/* An interface got another name: Linux's "move", with where it was before.
 * udev waits for it after it renamed a card and makes its links and records
 * under the new name. */
void sysfs_net_moved(netdev_t *d, const char *old)
{
	char path[256], env[512];
	int k = net_home(d, path, sizeof path);
	if (k < 0) return;
	int n = put_str(env, "DEVPATH_OLD=");
	memcpy(env + n, path, (size_t)k - strlen(d->name));    /* the same directory */
	n += k - (int)strlen(d->name);
	n += put_str(env + n, old);
	env[n++] = '\n';
	n += sysfs_net_keys(d, env + n);
	uevent_emit("move", path, "net", env, (size_t)n);
}

void sysfs_net_event(netdev_t *d, const char *action)
{
	char path[256], env[128];
	if (net_home(d, path, sizeof path) < 0) return;
	uevent_emit(action, path, "net", env, (size_t)sysfs_net_keys(d, env));
}

/* An event for a block device that has a node (a kernel-only one has nothing
 * for udev to make): called when one is registered */
void sysfs_block_uevent(block_device_t *b, const char *action)
{
	sysfs_block_uevent_env(b, action, "");
}

void sysfs_block_uevent_env(block_device_t *b, const char *action, const char *own)
{
	char env[224], path[256];
	if (!b || b->kernel_only || strlen(own) > 64) return;
	int n = put_str(env, own);
	n += blk_uevent_env(b, env + n);
	if (blk_home(b, path, sizeof path) < 0) return;
	uevent_emit(action, path, "block", env, (size_t)n);
}

/* /sys/block/NAME files: read-only flag, refused writes, ids, size, transfers. */
static int sysfs_blk_fill(int type, int dev, char *tmp)
{
	int n = 0;
	switch (type) {
	case SF_BLK_RO: {
		block_device_t *b = block_device_get(dev);
		n = put_str(tmp, b && b->ro ? "1\n" : "0\n");
		break;
	}
	case SF_BLK_RO_DENIED: {
		block_device_t *b = block_device_get(dev);
		if (b) { n = put_u64(tmp, b->ro_denied); tmp[n++] = '\n'; }
		break;
	}
	case SF_BLK_IOFAIL:   /* commands left to time out on purpose (block.c) */
		if (block_device_get(dev)) {
			int left = block_device_get(dev)->io_timeout_fail;
			n = put_u64(tmp, (uint64_t)(left > 0 ? left : 0)); tmp[n++] = '\n';
		}
		break;   /* io-timeout-fail */
	case SF_BLK_ID: {
		block_device_t *b = block_device_get(dev);
		if (b) n = block_device_ids(b, tmp, 4096);
		break;
	}
	case SF_BLK_DEV: {   /* "MAJ:MIN", as Linux's disk_devt attribute */
		block_device_t *b = block_device_get(dev);
		if (b && b->devno) {
			n = put_u64(tmp, b->devno >> 8);
			tmp[n++] = ':';
			n += put_u64(tmp + n, b->devno & 0xff);
			tmp[n++] = '\n';
		}
		break;
	}
	case SF_BLK_UEVENT: {   /* Linux's uevent: the numbers, the /dev name, disk or partition */
		block_device_t *b = block_device_get(dev);
		if (b) n = blk_uevent_env(b, tmp);
		break;
	}
	case SF_BLK_PARTNO: case SF_BLK_START: {   /* a partition's number, its first block */
		block_device_t *b = block_device_get(dev);
		if (b && b->parent) { n = put_u64(tmp, type == SF_BLK_PARTNO ? (uint64_t)b->part_no : b->part_start); tmp[n++] = '\n'; }
		break;
	}
	case SF_BLK_SIZE: {
		block_device_t *b = block_device_get(dev);
		if (b) { n = put_u64(tmp, b->size_blocks); tmp[n++] = '\n'; }
		break;
	}
	case SF_BLK_STAT: {
		block_device_t *b = block_device_get(dev);
		if (b) {
			uint64_t f[BLOCK_STAT_FIELDS];
			block_stat(b, f);
			for (int i = 0; i < BLOCK_STAT_FIELDS; i++) {
				n += put_u64(tmp + n, f[i]);
				tmp[n++] = i == BLOCK_STAT_FIELDS - 1 ? '\n' : ' ';
			}
		}
		break;
	}
	}
	return n;
}

/* The i-th of disk d's driver's own files, NULL past the end */
static const block_attr_t *blk_attr(int d, int i)
{
	const block_device_t *b = block_device_get(d);
	const block_attr_t *a = b ? b->attrs : NULL;
	for (; a && a->name; a++) if (i-- == 0) return a;
	return NULL;
}

static ssize_t blk_attr_write(const sysfs_priv_t *pr, const void *buf, size_t len)
{
	char val[128];
	const block_attr_t *a = blk_attr(pr->dev, pr->type - SF_BLKATTR0);
	if (!a) return -ENODEV;
	if (!a->store) return -EIO;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (len > sizeof val) return -EINVAL;
	if (fop_copy_from(val, buf, len) != 0) return -EFAULT;
	int r = a->store(block_device_get(pr->dev), val, len);
	return r ? r : (ssize_t)len;
}

static ssize_t sysfs_file_read(vfs_file_t *f, void *buf, size_t len)
{
	sysfs_priv_t *pr = f->inode->priv;
	if (!pr) return -1;
	/* sysfs_file_poll: read since open, and for tty0/active which switch it saw */
	f->priv = pr->type == SF_TTY_ACTIVE ? (void *)(uintptr_t)((uint64_t)vt_switch_gen() + 2) : SYSFS_SEEN;
	if (pr->type == SF_PSTORE_LOG || pr->type == SF_PSTORE_INFO) {
		/* the last boot's kernel log: the kernel's own words, as dmesg is (CAP_SYSLOG) */
		process_t *me = task_current();
		if (!capable_task(me, CAP_SYSLOG) && !capable_task(me, CAP_SYS_ADMIN)) return -EPERM;
	}
	if (pr->type == SF_PSTORE_LOG) return pstore_log_read(f, buf, len);

	uint64_t phys = (uint64_t)buddy_alloc(0);
	if (!phys) return -1;
	char *tmp = (char *)PHYS_TO_VIRT(phys);
	int n = 0;

	switch (pr->type) {
	case SF_NET_ADDR: case SF_NET_MTU: case SF_NET_STATE: case SF_NET_IFINDEX: case SF_NET_UEVENT:
	case SF_NET_ATTR0 ... SF_NET_STAT0 + NETSTAT_NFILES - 1:
		n = sysfs_net_fill(pr->type, pr->dev, tmp);
		if (n < 0) { buddy_free(phys, 0); return n; }
		break;
	case SF_PHY_INDEX: case SF_PHY_NAME: case SF_PHY_ADDR: n = sysfs_phy_fill(pr->type, pr->dev, tmp); break;
	case SF_KEXEC_LOADED: tmp[0] = kexec_loaded() ? '1' : '0'; tmp[1] = '\n'; n = 2; break;
	case SF_MEMMAP_START ... SF_MEMMAP_TYPE: n = memmap_fill(pr->type, pr->dev, tmp); break;
	case SF_UEVENT_SEQNUM: n = put_u64(tmp, uevent_seqnum()); tmp[n++] = '\n'; break;
#if IS_ENABLED(CONFIG_MODULE_LOAD)
	case SF_MODULE_STATE: case SF_MODULE_REFS: case SF_MODULE_SIZE: {
		module_view_t v;
		if (module_view(pr->dev, &v) != 1) { buddy_free(phys, 0); return -ENODEV; }
		n = pr->type == SF_MODULE_STATE ? put_str(tmp, v.state)
		                                : (int)put_u64(tmp, pr->type == SF_MODULE_REFS ? (uint64_t)v.refs : v.size);
		tmp[n++] = '\n';
		break;
	}
#endif
	case SF_TTY_DEV: case SF_TTY_UEVENT: case SF_TTY_ACTIVE: n = sysfs_tty_fill(pr->type, pr->dev, tmp); break;
	case SF_PCI_VENDOR: case SF_PCI_DEVICE: case SF_PCI_CAPS:
		n = sysfs_pci_fill(pr->type, pr->dev, tmp);
		break;
	case SF_PCI_CLASS ... SF_PCI_UEVENT:
		n = sysfs_pci_more(pr->type, pr->dev, tmp);
		break;
	case SF_OSTYPE:    n = put_str(tmp, task_current()->uname_linux ? "Linux\n" : "Ranix\n");  break;
	case SF_EFI_PLATSIZE: n = put_u64(tmp, (uint64_t)firmware_booted_efi()); tmp[n++] = '\n'; break;
	case SF_OSRELEASE: n = put_str(tmp, ranix_uts_release()); n += put_str(tmp + n, "\n"); break;
	case SF_HOSTNAME:  n = put_str(tmp, current_uts()->nodename); tmp[n++] = '\n'; break;
	case SF_BLK_RO: case SF_BLK_RO_DENIED: case SF_BLK_ID: case SF_BLK_SIZE: case SF_BLK_STAT: case SF_BLK_DEV:
	case SF_BLK_UEVENT: case SF_BLK_PARTNO: case SF_BLK_START: case SF_BLK_IOFAIL:
		n = sysfs_blk_fill(pr->type, pr->dev, tmp);
		break;
	case SF_BLKQ0 ... SF_BLKQ0 + SF_BLKQ_N - 1:
		n = sysfs_blkq_fill(pr->type - SF_BLKQ0, pr->dev, tmp);
		break;
	case SF_DISK0 ... SF_DISK0 + SF_DISK_N - 1:
		n = put_u64(tmp, disk_nums[pr->type - SF_DISK0].get(block_device_get(pr->dev)));
		tmp[n++] = '\n';
		break;
	case SF_LOOP0 ... SF_LOOP0 + SF_LOOP_N - 1:
		n = loop_attr(block_device_get(pr->dev), pr->type - SF_LOOP0, tmp, 4096);
		if (n < 0) { buddy_free(phys, 0); return -ENODEV; }   /* unbound since the open */
		break;
	case SF_CPU_ONLINE:
	case SF_CPU_POSSIBLE:
		if (smp_ncpus <= 1) { n = put_str(tmp, "0\n"); }
		else { n = put_str(tmp, "0-"); n += put_u64(tmp + n, (uint64_t)(smp_ncpus - 1)); tmp[n++] = '\n'; }
		break;
	case SF_CGROUP_CTRL:  n = put_str(tmp, "cpu memory pids freezer\n"); break;
	case SF_CGROUP_PROCS: n = put_str(tmp, "1\n"); break;
	case SF_THP_ENABLED:  n = put_str(tmp, "always [madvise] never\n"); break;
	case SF_TOUCHPAD: {                  /* what the pad said, then the choices written to it */
		n = ps2_aux_report ? ps2_aux_report((char *)tmp, 128) : 0;
		if (syn_options) n += syn_options((char *)tmp + n, 64);
		break;
	}
	case SF_VOLUME: n = put_u64(tmp, (uint64_t)sound_volume()); tmp[n++] = '\n'; break;
	case SF_CSTATE: {
		n = put_u64(tmp, (uint64_t)arch_idle_get()); tmp[n++] = '\n';
		break;
	}
	case SF_BACKLIGHT: {
		int v = backlight_get();
		if (v < 0) { buddy_free(phys, 0); return -ENODEV; }   /* no panel to ask */
		n = put_u64(tmp, (uint64_t)v); tmp[n++] = '\n';
		break;
	}
	case SF_LID: {
		int l = power_lid_get();
		n = put_str(tmp, l < 0 ? "unknown\n" : l ? "open\n" : "closed\n");
		break;
	}
	case SF_KEYMAP: {
		const char *m = input_keymap == KEYMAP_TR ? "tr\n" : "us\n";
		n = 3; memcpy(tmp, m, 3); break;
	}
	case SF_NR_HUGEPAGES:  n = put_u64(tmp, (uint64_t)huge2m_nr_total()); tmp[n++] = '\n'; break;
	case SF_BLKATTR0 ... SF_BLKATTR0 + BLOCK_ATTR_MAX - 1: {
		const block_attr_t *a = blk_attr(pr->dev, pr->type - SF_BLKATTR0);
		n = !a ? -ENODEV : !a->show ? -EIO : a->show(block_device_get(pr->dev), tmp, PAGE_SIZE);
		if (n < 0) { buddy_free(phys, 0); return n; }
		break;
	}
	case SF_FREE_HUGEPAGES: n = put_u64(tmp, (uint64_t)huge2m_nr_free()); tmp[n++] = '\n'; break;
	case SF_PSTORE_INFO:    n = pstore_prev_summary(tmp, 4096); break;
	default:           n = 0; break;
	}

	ssize_t ret = 0;
	if (f->pos < (off_t)n) {
		size_t avail = (size_t)(n - f->pos);
		if (len > avail) len = avail;
		if (fop_copy_to(buf, tmp + (size_t)f->pos, len) != 0) { buddy_free(phys, 0); return -EFAULT; }
		f->pos += (off_t)len;
		ret = (ssize_t)len;
	}
	buddy_free(phys, 0);
	return ret;
}

/* The person's knobs (volume, brightness, touchpad) belong to a group: its
 * members may turn them without CAP_SYS_ADMIN. */
static gid_t sysfs_knob_gid(int type)
{
	return type == SF_VOLUME ? DEVFS_GID_AUDIO : type == SF_BACKLIGHT ? DEVFS_GID_VIDEO :
	       type == SF_TOUCHPAD ? DEVFS_GID_INPUT : 0;
}

static int sysfs_may_turn(int type)
{
	process_t *p = task_current();
	gid_t g = sysfs_knob_gid(type);
	if (capable_task(p, CAP_SYS_ADMIN)) return 1;
	if (!g || !p) return 0;
	return p->egid == g || groups_has(p, g);
}

static void tty_home(int i, char *path);

/* A write to a device's uevent file sends its event again (udevadm trigger):
 * the action and optional "UUID KEY=VALUE..." of Linux's synthetic uevents.
 * The file is root's (0644), as on Linux. */
static ssize_t sysfs_uevent_write(sysfs_priv_t *pr, const void *buf, size_t len)
{
	char kbuf[512], env[320], path[256];
	if (len >= sizeof(kbuf)) return -EINVAL;
	if (fop_copy_from(kbuf, buf, len) != 0) return -EFAULT;
	const char *subsys;
	int n;
	if (pr->type == SF_BLK_UEVENT) {
		block_device_t *b = block_device_get(pr->dev);
		if (!b) return -ENODEV;
		n = blk_uevent_env(b, env);
		if (blk_home(b, path, sizeof path) < 0) return -ENODEV;
		subsys = "block";
	} else if (pr->type == SF_PCI_UEVENT) {
		n = sysfs_pci_more(SF_PCI_UEVENT, pr->dev, env);
		if (sysfs_pci_devpath(pr->dev, path, sizeof path) < 0) return -ENODEV;
		subsys = "pci";
	} else if (pr->type == SF_TTY_UEVENT) {
		n = sysfs_tty_fill(SF_TTY_UEVENT, pr->dev, env);
		if (n <= 0) return -ENODEV;
		tty_home(pr->dev, path);
		subsys = "tty";
	} else {
		netdev_t *d = net_dev_by_index(current_net_ns(), pr->dev);
		if (!d) return -ENODEV;
		n = sysfs_net_fill(SF_NET_UEVENT, pr->dev, env);
		if (net_home(d, path, sizeof path) < 0) return -ENODEV;
		subsys = "net";
	}
	return uevent_synth(kbuf, len, path, subsys, env, (size_t)n);
}

static ssize_t sysfs_file_write(vfs_file_t *f, const void *buf, size_t len)
{
	sysfs_priv_t *pr = f->inode->priv;
	if (pr && (pr->type == SF_BLK_UEVENT || pr->type == SF_NET_UEVENT || pr->type == SF_TTY_UEVENT || pr->type == SF_PCI_UEVENT))
		return sysfs_uevent_write(pr, buf, len);
	if (pr && pr->type >= SF_BLKATTR0 && pr->type < SF_BLKATTR0 + BLOCK_ATTR_MAX) return blk_attr_write(pr, buf, len);
	if (!pr || (pr->type != SF_BACKLIGHT && pr->type != SF_CSTATE && pr->type != SF_NR_HUGEPAGES && pr->type != SF_KEYMAP && pr->type != SF_VOLUME && pr->type != SF_TOUCHPAD && pr->type != SF_BLK_IOFAIL)) return -EINVAL;
	char kbuf[32];
	size_t n = len < sizeof(kbuf) ? len : sizeof(kbuf);
	if (fop_copy_from(kbuf, buf, n) != 0) return -EFAULT;
	if (pr->type == SF_BLK_IOFAIL) {         /* the next N commands time out (block.c), root's */
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
		block_device_t *b = block_device_get(pr->dev);
		if (!b) return -ENODEV;
		long v = 0;
		size_t j = 0;
		for (; j < n && kbuf[j] >= '0' && kbuf[j] <= '9' && v < 1000000; j++) v = v * 10 + (kbuf[j] - '0');
		if (!j) return -EINVAL;
		__atomic_store_n(&b->io_timeout_fail, (int)v, __ATOMIC_RELAXED);
		return (ssize_t)len;
	}   /* io-timeout-fail */
	if (pr->type == SF_VOLUME) {
		long pct = 0;
		if (!sysfs_may_turn(SF_VOLUME)) return -1;
		for (size_t j = 0; j < n && kbuf[j] >= '0' && kbuf[j] <= '9'; j++) pct = pct * 10 + (kbuf[j] - '0');
		sound_set_volume((int)pct);
		return (ssize_t)len;
	}
	if (pr->type == SF_CSTATE) {
		long v = 0;
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
		for (size_t j = 0; j < n && kbuf[j] >= '0' && kbuf[j] <= '9'; j++) v = v * 10 + (kbuf[j] - '0');
		int e = arch_idle_set((int)v);
		return e ? e : (ssize_t)len;
	}
	if (pr->type == SF_BACKLIGHT) {
		long pct = 0;
		if (!sysfs_may_turn(SF_BACKLIGHT)) return -1;
		for (size_t j = 0; j < n && kbuf[j] >= '0' && kbuf[j] <= '9'; j++) pct = pct * 10 + (kbuf[j] - '0');
		int e = backlight_set((int)pct);
		return e ? e : (ssize_t)len;
	}
	if (pr->type == SF_TOUCHPAD) {           /* "tap 0|1", "tap3 0|1", "middle 0|1" (synaptics.h) */
		if (!sysfs_may_turn(SF_TOUCHPAD)) return -1;
		if (!syn_option || syn_option(kbuf, n) != 0) return -EINVAL;
		return (ssize_t)len;
	}
	if (pr->type == SF_KEYMAP) {
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
		/* the console's keymaps (KDGKBENT shows them) become the built-in ones */
		if (n >= 2 && kbuf[0] == 't' && kbuf[1] == 'r') vt_kbd_load_builtin(KEYMAP_TR);
		else if (n >= 2 && kbuf[0] == 'u' && kbuf[1] == 's') vt_kbd_load_builtin(KEYMAP_US);
		else return -EINVAL;
		return (ssize_t)len;
	}
	/* nr_hugepages reserves physical memory: root's decision, not the mode bits' */
	if (!sysfs_may_turn(SF_NR_HUGEPAGES)) return -1;
	long v = 0; size_t i = 0;
	while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') { v = v * 10 + (kbuf[i] - '0'); i++; }
	huge2m_nr_set(v);
	return (ssize_t)len;
}

/* sysfs attributes can be watched, as Linux's kernfs: always readable and
 * writable, plus POLLPRI|POLLERR until this open has read the attribute, and
 * again after a change it has not read (sysfs_notify): tty0/active changes
 * with each VT switch. systemd-logind watches it this way to start a getty on
 * the VT brought in front (autovt@), and would not start at all when epoll
 * refused the file (EPERM). The per-open mark is f->priv, which sysfs files
 * do not otherwise use: SYSFS_SEEN, or for tty0/active the switch count it
 * read plus 2. */
static int sysfs_file_poll(vfs_file_t *f)
{
	int bits = POLLIN_SET | POLLOUT_SET;
	sysfs_priv_t *pr = f->inode ? f->inode->priv : NULL;
	int changed = pr && pr->type == SF_TTY_ACTIVE && f->priv &&
	              (uintptr_t)f->priv != (uintptr_t)((uint64_t)vt_switch_gen() + 2);
	if (!f->priv || changed) bits |= POLLPRI | POLLERR;
	return bits;
}

/* A file opens only for what its mode names a bit for, root included: there is
 * nothing behind it to read, or to write. EACCES at the open, as Linux, where a
 * shell's redirection reports it, and not an error of the first write. */
static int sysfs_file_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)f;
	int acc = flags & 3;
	if (acc != O_WRONLY && !(in->mode & 0444)) return -EACCES;
	if (acc != O_RDONLY && !(in->mode & 0222)) return -EACCES;
	return 0;
}
static struct poll_src *sysfs_file_poll_src(vfs_file_t *f)
{
	sysfs_priv_t *pr = f->inode ? f->inode->priv : NULL;
	return pr && pr->type == SF_TTY_ACTIVE ? &vt_switch_src : NULL;
}
static vfs_fops_t sysfs_file_fops = {
	.open = sysfs_file_open, .read = sysfs_file_read, .write = sysfs_file_write,
	.poll = sysfs_file_poll, .poll_src = sysfs_file_poll_src,
};

/* nr_hugepages is writable; other sysfs files are read-only. */
static vfs_inode_t *sysfs_file_rw(int type, int dev)
{
	vfs_inode_t *in = sysfs_file(type, dev);
	if (in) {
		gid_t g = sysfs_knob_gid(type);
		in->mode = S_IFREG | (g ? 0664 : 0644);
		in->gid  = g;
	}
	return in;
}

/* The fixed skeleton where file systems are mounted: /sys itself, /sys/fs
 * (cgroup, pstore, bpf) and /sys/kernel (debug, tracing, security, config).
 * Its names never change, so their dentries are kept, which a mount needs: a
 * mount point must be a real dentry, and below an uncached directory every
 * dentry is a per-task slot. What these directories hold stays uncached. */
static vfs_inode_t *sysfs_mountdir(vfs_iops_t *iops)
{
	vfs_inode_t *in = sysfs_dir(iops, -1);
	if (in) in->no_cache = 0;
	return in;
}

/* ── /sys (root): kernel/, class/ ────────────────────────────── */
static vfs_inode_t *sysfs_root_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "kernel")  == 0) return sysfs_mountdir(&sysfs_kernel_iops);
	if (strcmp(name, "class")   == 0) return sysfs_dir(&sysfs_class_iops, -1);
	if (strcmp(name, "block")   == 0) return sysfs_dir(&sysfs_block_iops, -1);
	if (strcmp(name, "devices") == 0) return sysfs_dir(&sysfs_devices_iops, -1);
	if (strcmp(name, "fs")      == 0) return sysfs_mountdir(&sysfs_fs_iops);
	if (strcmp(name, "bus")     == 0) return sysfs_dir(&sysfs_bus_iops, -1);
	if (strcmp(name, "dev")     == 0) return sysfs_dir(&sysfs_devroot_iops, -1);
	if (strcmp(name, "power")   == 0) return power_sysfs_root();
	if (strcmp(name, "firmware") == 0) return sysfs_dir(&sysfs_firmware_iops, -1);
	/* modules: Ranix has none to load, but the directory is always there on
	 * Linux (udev up to v241 failed its subsystem scan without it), with one
	 * directory per built-in module */
	if (strcmp(name, "module")  == 0) return sysfs_dir(&sysfs_module_iops, -1);
	return NULL;
}
static int sysfs_root_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	const char *names[] = { "kernel", "class", "block", "devices", "fs", "bus", "dev", "power", "firmware", "module" };
	if (idx >= 10) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}

/* ── /sys/firmware/efi ───────────────────────────────────────── */
/* Present only when the machine booted through UEFI, as on Linux: installers,
 * efibootmgr and bootctl test for this directory to tell UEFI from BIOS, read
 * fw_platform_size for the firmware's word size, and mount efivarfs on efivars
 * (kept empty: Ranix runs no EFI runtime services, so there are no variables). */
static int booted_efi(void) { return firmware_booted_efi && firmware_booted_efi(); }
/* memmap/N/{start,end,type}: the firmware's memory map as the boot loader told
 * it, where the arch keeps it (Linux: CONFIG_FIRMWARE_MEMMAP). A program that
 * loads the next kernel (kexec) reads it. */
__attribute__((weak)) int firmware_map_at(uint32_t i, uint64_t *base, uint64_t *len, uint32_t *type)
{
	(void)i; (void)base; (void)len; (void)type;
	return -1;
}
static int memmap_has(int i)
{
	uint64_t b, l;
	uint32_t t;
	return i >= 0 && firmware_map_at((uint32_t)i, &b, &l, &t) == 0;
}
static int memmap_fill(int type, int i, char *tmp)
{
	uint64_t b, l;
	uint32_t t;
	if (firmware_map_at((uint32_t)i, &b, &l, &t)) return 0;
	if (type == SF_MEMMAP_START) return ksnprintf(tmp, 32, "0x%llx\n", (unsigned long long)b);
	if (type == SF_MEMMAP_END) return ksnprintf(tmp, 32, "0x%llx\n", (unsigned long long)(b + l - 1));
	return put_str(tmp, t == 1 ? "System RAM\n" : t == 3 ? "ACPI Tables\n" : t == 4 ? "ACPI Non-volatile Storage\n" :
	                    t == 5 ? "Unusable memory\n" : "Reserved\n");
}
static const char *const memmap_names[] = { "start", "end", "type" };
static vfs_inode_t *sysfs_mement_lookup(vfs_inode_t *dir, const char *name)
{
	for (int k = 0; k < 3; k++)
		if (strcmp(name, memmap_names[k]) == 0) return sysfs_file(SF_MEMMAP_START + k, ((sysfs_priv_t *)dir->priv)->dev);
	return NULL;
}
static int sysfs_mement_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 3) return -1;
	out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	out->name[put_str(out->name, memmap_names[idx])] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_memmap_lookup(vfs_inode_t *dir, const char *name)
{
	int i = 0, n = 0;
	(void)dir;
	for (; name[n] >= '0' && name[n] <= '9' && n < 4; n++) i = i * 10 + name[n] - '0';
	if (!n || name[n] || (n > 1 && name[0] == '0') || !memmap_has(i)) return NULL;
	return sysfs_dir(&sysfs_mement_iops, i);
}
static int sysfs_memmap_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (!memmap_has((int)idx)) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	out->name[put_u64(out->name, idx)] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_firmware_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (booted_efi() && strcmp(name, "efi") == 0) return sysfs_dir(&sysfs_efi_iops, -1);
	if (memmap_has(0) && strcmp(name, "memmap") == 0) return sysfs_dir(&sysfs_memmap_iops, -1);
	return NULL;
}
static int sysfs_firmware_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	const char *names[2];
	uint32_t n = 0;
	(void)dir;
	if (booted_efi()) names[n++] = "efi";
	if (memmap_has(0)) names[n++] = "memmap";
	if (idx >= n) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	out->name[put_str(out->name, names[idx])] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_efi_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "fw_platform_size") == 0) return sysfs_file(SF_EFI_PLATSIZE, -1);
	if (strcmp(name, "efivars") == 0)          return sysfs_dir(&sysfs_empty_iops, -1);
	return NULL;
}
static int sysfs_efi_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = 0; out->next_off = idx + 1;
	const char *nm = idx == 0 ? "fw_platform_size" : "efivars";
	out->mode = idx == 0 ? (S_IFREG | 0444) : (S_IFDIR | 0555);
	put_str(out->name, nm); out->name[strlen(nm)] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_empty_lookup(vfs_inode_t *dir, const char *name) { (void)dir; (void)name; return NULL; }
static int sysfs_empty_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out) { (void)dir; (void)idx; (void)out; return -1; }

/* ── /sys/module: the Linux modules whose work Ranix does built in ──────────
 * Linux shows a directory here for every loaded module and for built-in ones
 * (with parameters or a version); kmod reads a directory without an
 * initstate file as a built-in module, and scripts and units test
 * /sys/module/NAME to see whether a driver is there. Each entry below names
 * the Linux module and stands for Ranix code that does its job on that arch;
 * a filesystem's entry goes with its CONFIG_FS_ option. The same list is the
 * image's /lib/modules/$(uname -r)/modules.builtin (tools/modules-builtin.sh),
 * so modprobe and systemd-modules-load call these built in instead of
 * failing to find them. One entry per line: the tool reads them. */
#define MOD_X86  1
#define MOD_ARM  2   /* 64 bits */
#define MOD_MIPS 4
#define MOD_A32  8   /* 32-bit ARM */
#define MOD_ALL  (MOD_X86 | MOD_ARM | MOD_MIPS | MOD_A32)   /* asm/arch.h: ARCH_MODULES is the one this kernel is for */
static const struct { const char *name; uint8_t arch, on; } builtin_modules[] = {
	{ "ahci",          MOD_X86, 1 },   /* drivers/block/ahci.c */
	{ "libahci",       MOD_X86, 1 },
	{ "libata",        MOD_X86, 1 },   /* drivers/block/ata.c */
	{ "nvme",          MOD_X86, 1 },   /* drivers/block/nvme.c */
	{ "nvme_core",     MOD_X86, 1 },
	{ "virtio_blk",    MOD_X86 | MOD_ARM | MOD_A32, 1 },
	{ "loop",          MOD_ALL, 1 },   /* drivers/block/loop.c */
	{ "zram",          MOD_ALL, 1 },   /* drivers/block/zram.c */
	{ "dm_mod",        MOD_ALL, 1 },   /* drivers/block/dm.c */
	{ "xhci_hcd",      MOD_X86, 1 },   /* drivers/usb/xhci.c */
	{ "xhci_pci",      MOD_X86, 1 },
	{ "uhci_hcd",      MOD_X86, 1 },   /* drivers/usb/uhci.c */
	{ "usbhid",        MOD_X86, 1 },   /* drivers/usb/hid_kbd.c */
	{ "hid_generic",   MOD_X86, 1 },
	{ "usb_storage",   MOD_X86, 1 },   /* drivers/usb/usb_bot.c */
	{ "virtio_pci",    MOD_X86, 1 },   /* drivers/virtio/virtio_pci.c */
	{ "virtio_net",    MOD_X86 | MOD_ARM | MOD_A32, 1 },
	{ "e1000",         MOD_X86, 1 },   /* drivers/net/e1000.c */
	{ "r8169",         MOD_X86, 1 },   /* drivers/net/rtl8168.c */
	{ "mt7921e",       MOD_X86, 1 },   /* drivers/net/mt7922.c */
	{ "genet",         MOD_ARM, 1 },   /* drivers/net/bcmgenet.c */
	{ "snd_hda_intel", MOD_X86, 1 },   /* drivers/sound/hda.c */
	{ "iTCO_wdt",      MOD_X86, 1 },   /* drivers/watchdog/itco.c */
	{ "i8042",         MOD_X86, 1 },   /* drivers/input/ps2 */
	{ "atkbd",         MOD_X86, 1 },
	{ "psmouse",       MOD_X86, 1 },
	{ "evdev",         MOD_ALL, 1 },   /* drivers/input/input_dev.c */
	{ "i915",          MOD_X86, 1 },   /* drivers/gpu/drm/i915 */
	{ "virtio_gpu",    MOD_X86, 1 },   /* drivers/gpu/drm/virtio */
	{ "kvm",           MOD_X86, 1 },   /* arch/x86_64/kvm*.c, vmx.c */
	{ "kvm_intel",     MOD_X86, 1 },
	{ "af_packet",     MOD_ALL, 1 },   /* kernel/net/socket.c */
	{ "ipv6",          MOD_ALL, 1 },   /* kernel/net/ipv6.c */
	{ "ext4",          MOD_ALL, IS_ENABLED(CONFIG_FS_EXT2) },   /* kernel/fs/ext2.c */
	{ "ext2",          MOD_ALL, IS_ENABLED(CONFIG_FS_EXT2) },
	{ "fat",           MOD_ALL, IS_ENABLED(CONFIG_FS_FAT) },    /* kernel/fs/fat.c */
	{ "vfat",          MOD_ALL, IS_ENABLED(CONFIG_FS_FAT) },
	{ "msdos",         MOD_ALL, IS_ENABLED(CONFIG_FS_FAT) },
	{ "isofs",         MOD_ALL, IS_ENABLED(CONFIG_FS_ISO9660) },   /* kernel/fs/iso9660.c */
	{ "overlay",       MOD_ALL, IS_ENABLED(CONFIG_FS_OVERLAY) },   /* kernel/fs/overlay.c */
	{ "exfat",         MOD_ALL, 1 },   /* kernel/fs/exfat.c */
	{ "ntfs3",         MOD_ALL, 1 },   /* kernel/fs/ntfs.c */
	{ "binfmt_misc",   MOD_ALL, IS_ENABLED(CONFIG_BINFMT_MISC) },   /* kernel/fs/binfmt_misc.c */
};
#define BUILTIN_MODULES (sizeof builtin_modules / sizeof builtin_modules[0])

static int builtin_module_here(size_t i)
{
	return (builtin_modules[i].arch & ARCH_MODULES) && builtin_modules[i].on;
}

#if IS_ENABLED(CONFIG_MODULE_LOAD)
int module_name_builtin(const char *name)
{
	for (size_t i = 0; i < BUILTIN_MODULES; i++)
		if (builtin_module_here(i) && !strcmp(name, builtin_modules[i].name)) return 1;
	return 0;
}

/* A module from a file: what kmod's lsmod and rmmod read of it. The directory
 * holds its place in the module table; a file read after the module left is ENODEV. */
static const struct { const char *name; int type; } module_files[] = {
	{ "initstate", SF_MODULE_STATE }, { "refcnt", SF_MODULE_REFS }, { "coresize", SF_MODULE_SIZE },
};
static vfs_inode_t *sysfs_loaded_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *p = dir->priv;
	if (!p) return NULL;
	if (!strcmp(name, "holders")) return sysfs_dir(&sysfs_empty_iops, -1);
	for (size_t i = 0; i < sizeof module_files / sizeof module_files[0]; i++)
		if (!strcmp(name, module_files[i].name)) return sysfs_file(module_files[i].type, p->dev);
	return NULL;
}
static int sysfs_loaded_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	const size_t files = sizeof module_files / sizeof module_files[0];
	if (idx > files) return -1;
	const char *name = idx < files ? module_files[idx].name : "holders";
	out->ino = 0; out->next_off = idx + 1;
	out->mode = idx < files ? S_IFREG | 0444 : S_IFDIR | 0555;
	put_str(out->name, name);
	out->name[strlen(name)] = '\0';
	return 0;
}
INO_DIR_IOPS(sysfs_loaded_iops, sysfs_loaded_lookup, sysfs_loaded_readdir);
#endif

static vfs_inode_t *sysfs_module_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (size_t i = 0; i < BUILTIN_MODULES; i++)
		if (builtin_module_here(i) && !strcmp(name, builtin_modules[i].name))
			return sysfs_dir(&sysfs_empty_iops, -1);
#if IS_ENABLED(CONFIG_MODULE_LOAD)
	module_view_t v;
	for (int i = 0, r; (r = module_view(i, &v)) >= 0; i++)
		if (r && !strcmp(name, v.name)) return sysfs_born_dir(&sysfs_loaded_iops, i, v.born);
#endif
	return NULL;
}

static int sysfs_module_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	for (size_t i = idx; i < BUILTIN_MODULES; i++) {
		if (!builtin_module_here(i)) continue;
		out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = (uint32_t)i + 1;
		put_str(out->name, builtin_modules[i].name);
		out->name[strlen(builtin_modules[i].name)] = '\0';
		return 0;
	}
#if IS_ENABLED(CONFIG_MODULE_LOAD)
	module_view_t v;
	for (int i = idx > BUILTIN_MODULES ? (int)(idx - BUILTIN_MODULES) : 0, r; (r = module_view(i, &v)) >= 0; i++) {
		if (!r) continue;
		out->ino = ino_born(v.born, 0); out->mode = S_IFDIR | 0555; out->next_off = (uint32_t)(BUILTIN_MODULES + (size_t)i + 1);
		put_str(out->name, v.name);
		out->name[strlen(v.name)] = '\0';
		return 0;
	}
#endif
	return -1;
}

/* ── /sys/kernel ─────────────────────────────────────────────── */
static const struct { const char *name; int type; } kernel_files[] = {
	{ "ostype", SF_OSTYPE }, { "osrelease", SF_OSRELEASE }, { "hostname", SF_HOSTNAME },
};
static vfs_inode_t *sysfs_kernel_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "mm") == 0) return sysfs_dir(&sysfs_mm_iops, -1);
	if (strcmp(name, "keymap") == 0) return sysfs_file_rw(SF_KEYMAP, -1);
	if (strcmp(name, "volume") == 0) return sysfs_file_rw(SF_VOLUME, -1);
	if (strcmp(name, "touchpad") == 0) return sysfs_file_rw(SF_TOUCHPAD, -1);
	if (strcmp(name, "backlight") == 0) return sysfs_file_rw(SF_BACKLIGHT, -1);
	if (strcmp(name, "cstate") == 0) return sysfs_file_rw(SF_CSTATE, -1);
	if (strcmp(name, "lid") == 0) return sysfs_file(SF_LID, -1);   /* read only: open, closed, unknown */
	if (strcmp(name, "ranix_thermal") == 0) return thermal_sysfs_file();
	if (strcmp(name, "ranix_ec") == 0) return casper_ec_sysfs_file();
	if (strcmp(name, "kexec_loaded") == 0) return sysfs_file(SF_KEXEC_LOADED, -1);
	if (strcmp(name, "uevent_seqnum") == 0) return sysfs_file(SF_UEVENT_SEQNUM, -1);
	for (unsigned i = 0; i < 3; i++)
		if (strcmp(kernel_files[i].name, name) == 0)
			return sysfs_file(kernel_files[i].type, -1);
	return NULL;
}
static int sysfs_kernel_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx > 7) return -1;
	out->ino = 0; out->next_off = idx + 1;
	if (idx == 7) { out->mode = S_IFREG | 0444; put_str(out->name, "kexec_loaded"); out->name[12] = '\0'; return 0; }
	if (idx == 6) { out->mode = S_IFREG | 0444; put_str(out->name, "uevent_seqnum"); out->name[13] = '\0'; return 0; }
	if (idx == 4) { out->mode = S_IFREG | 0644; put_str(out->name, "keymap"); out->name[6] = '\0'; return 0; }
	if (idx == 5) { out->mode = S_IFREG | 0644; put_str(out->name, "volume"); out->name[6] = '\0'; return 0; }
	if (idx == 3) { out->mode = S_IFDIR | 0555; put_str(out->name, "mm"); out->name[2] = '\0'; return 0; }
	out->mode = S_IFREG | 0444;
	put_str(out->name, kernel_files[idx].name);
	out->name[strlen(kernel_files[idx].name)] = '\0';
	return 0;
}

/* ── /sys/kernel/mm/{transparent_hugepage,hugepages} ─────────── */
static vfs_inode_t *sysfs_mm_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "transparent_hugepage") == 0) return sysfs_dir(&sysfs_thp_iops, -1);
	if (strcmp(name, "hugepages") == 0)            return sysfs_dir(&sysfs_hugepages_iops, -1);
	return NULL;
}
static int sysfs_mm_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	const char *names[] = { "transparent_hugepage", "hugepages" };
	if (idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}

/* /sys/kernel/mm/hugepages/hugepages-2048kB — the 2 MB pool, Linux's path */
static vfs_inode_t *sysfs_hugepages_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "hugepages-2048kB") == 0) return sysfs_dir(&sysfs_hugepages2m_iops, -1);
	return NULL;
}
static int sysfs_hugepages_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx != 0) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = 1;
	put_str(out->name, "hugepages-2048kB"); out->name[16] = '\0';
	return 0;
}
static const struct { const char *name; int type; } hugepages2m_files[] = {
	{ "nr_hugepages", SF_NR_HUGEPAGES }, { "free_hugepages", SF_FREE_HUGEPAGES },
};
static vfs_inode_t *sysfs_hugepages2m_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "nr_hugepages") == 0)   return sysfs_file_rw(SF_NR_HUGEPAGES, -1);
	if (strcmp(name, "free_hugepages") == 0) return sysfs_file(SF_FREE_HUGEPAGES, -1);
	return NULL;
}
static int sysfs_hugepages2m_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = 0;
	out->mode = (idx == 0) ? (S_IFREG | 0644) : (S_IFREG | 0444);
	out->next_off = idx + 1;
	put_str(out->name, hugepages2m_files[idx].name);
	out->name[strlen(hugepages2m_files[idx].name)] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_thp_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "enabled") == 0) return sysfs_file(SF_THP_ENABLED, -1);
	return NULL;
}
static int sysfs_thp_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx != 0) return -1;
	out->ino = 0; out->mode = S_IFREG | 0644; out->next_off = 1;
	put_str(out->name, "enabled"); out->name[7] = '\0';
	return 0;
}

/* ── /sys/fs/cgroup ──────────────────────────────────────────── */
static vfs_inode_t *sysfs_fs_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "cgroup") == 0) return sysfs_dir(&sysfs_cgroup_iops, -1);
	if (strcmp(name, "pstore") == 0) return sysfs_dir(&sysfs_pstore_iops, -1);
	return NULL;
}
static int sysfs_fs_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "cgroup", "pstore" };
	if (idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}

/* ── /sys/fs/pstore: the boot before this one (Linux's names) ───
 * console-ramoops-0  its kernel log; ranix-previous  how it ended. Both absent when
 * there was no previous boot to read (first boot, or the RAM did not survive). */
static vfs_inode_t *pstore_file(int type)
{
	vfs_inode_t *in = sysfs_file(type, -1);
	if (in) {
		in->mode = S_IFREG | 0400;
		if (type == SF_PSTORE_LOG) in->size = pstore_prev_size();
	}
	return in;
}
static vfs_inode_t *sysfs_pstore_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (!pstore_prev_size()) return NULL;
	if (strcmp(name, "console-ramoops-0") == 0) return pstore_file(SF_PSTORE_LOG);
	if (strcmp(name, "ranix-previous") == 0)    return pstore_file(SF_PSTORE_INFO);
	return NULL;
}
static int sysfs_pstore_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "console-ramoops-0", "ranix-previous" };
	if (!pstore_prev_size() || idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFREG | 0400; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}
static const struct { const char *name; int type; } cgroup_files[] = {
	{ "cgroup.controllers", SF_CGROUP_CTRL }, { "cgroup.procs", SF_CGROUP_PROCS },
};
static vfs_inode_t *sysfs_cgroup_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (unsigned i = 0; i < 2; i++)
		if (strcmp(cgroup_files[i].name, name) == 0)
			return sysfs_file(cgroup_files[i].type, -1);
	return NULL;
}
static int sysfs_cgroup_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	put_str(out->name, cgroup_files[idx].name);
	out->name[strlen(cgroup_files[idx].name)] = '\0';
	return 0;
}

/* ── /sys/bus/pci and the PCI tree in /sys/devices ───────────────
 * Linux lays PCI functions out as the hardware nests them: a root bus (a host
 * bridge's) is /sys/devices/pci0000:BB, each function a directory named by its
 * address under the bridge it sits behind, and /sys/bus/pci/devices/ADDR is a
 * link into that tree. udev finds a device's parents by walking up the
 * directories above it (ID_PATH, Xorg's matching of card0 to its PCI function
 * so it opens the card once), so the class devices a function drives hang
 * below it too (drm/card0). */
static int pci_bdf_at(int i)
{
	uint8_t b, d, f;
	return pci_func_at(i, &b, &d, &f, NULL, NULL) ? -1 : (b << 8) | (d << 3) | f;
}
static int pci_bdf_index(int bdf)
{
	return pci_func_index((uint8_t)((bdf >> 8) & 0xff), (uint8_t)((bdf >> 3) & 0x1f), (uint8_t)(bdf & 7));
}
/* "0000:bb:dd.f", 12 characters */
static int put_bdf(char *o, int bdf)
{
	int n = put_str(o, "0000:");
	n += put_hex(o + n, (uint64_t)(bdf >> 8) & 0xff, 2, 0); o[n++] = ':';
	n += put_hex(o + n, (uint64_t)(bdf >> 3) & 0x1f, 2, 0); o[n++] = '.';
	o[n++] = (char)('0' + (bdf & 7));
	o[n] = '\0';
	return n;
}
static int sysfs_hexv(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}
/* the function a name "0000:bb:dd.f" stands for, if the bus has it; else -1 */
static int parse_bdf(const char *s)
{
	if (strlen(s) != 12 || memcmp(s, "0000:", 5) || s[7] != ':' || s[10] != '.') return -1;
	int b1 = sysfs_hexv(s[5]), b2 = sysfs_hexv(s[6]), d1 = sysfs_hexv(s[8]), d2 = sysfs_hexv(s[9]);
	int f = s[11] - '0';
	if (b1 < 0 || b2 < 0 || d1 < 0 || d2 < 0 || f < 0 || f > 7 || (d1 << 4 | d2) > 31) return -1;
	int bdf = (b1 << 12) | (b2 << 8) | ((d1 << 4 | d2) << 3) | f;
	return pci_bdf_index(bdf) < 0 ? -1 : bdf;
}

/* a listing's entry idx taken from another list (r: that one's answer): the
 * next one is idx + 1 here */
static int after(int r, uint32_t idx, vfs_dirent_t *out)
{
	if (r == 0) out->next_off = idx + 1;
	return r;
}

/* The function's directory below /sys: "/devices/pci0000:RR/<bridge>/.../<addr>",
 * its bridges outermost first. A loop of bridges (bus numbers a firmware got
 * wrong) is cut where it closes. Length, or -1 when it does not fit in cap. */
int sysfs_pci_devpath(int bdf, char *o, int cap)
{
	int i = pci_bdf_index(bdf), nf = pci_func_count(), depth = 0;
	if (i < 0) return -1;
	for (int u = pci_func_parent(i); u >= 0 && depth < nf; u = pci_func_parent(u)) depth++;
	int top = i;
	for (int k = 0; k < depth; k++) top = pci_func_parent(top);
	if (cap < 20 + 13 * (depth + 1)) return -1;
	int n = put_str(o, "/devices/pci0000:");
	n += put_hex(o + n, (uint64_t)(pci_bdf_at(top) >> 8) & 0xff, 2, 0);
	for (int k = depth; k >= 0; k--) {   /* the function k levels below it, from the top down */
		int at = i;
		for (int s = 0; s < k; s++) at = pci_func_parent(at);
		o[n++] = '/';
		n += put_bdf(o + n, pci_bdf_at(at));
	}
	o[n] = '\0';
	return n;
}

/* The link Linux's sysfs makes in directory from to to (both below /sys,
 * "/a/b"): up to the nearest directory that holds both and lies above to,
 * then down. So card0's device link is "../../../0000:00:02.0", not "../..":
 * programs take the function's address from the link's last name. */
int sysfs_relpath(const char *from, const char *to, char *buf, size_t sz)
{
	int nf = 0, nt = 0, common = 0;
	for (const char *p = from; *p; p++) nf += *p == '/';
	for (const char *p = to; *p; p++) nt += *p == '/';
	for (size_t i = 1; from[0] == '/' && to[0] == '/'; i++) {
		char x = from[i], y = to[i];
		int ex = x == '/' || !x, ey = y == '/' || !y;
		if (ex && ey) { common++; if (!x || !y) break; continue; }
		if (x != y || ex || ey) break;
	}
	if (common > nt - 1) common = nt - 1;
	const char *rest = to;
	for (int k = 0; k <= common; k++) rest = strchr(rest + (k ? 1 : 0), '/');
	size_t n = 0, rl = strlen(rest + 1);
	if ((size_t)(nf - common) * 3 + rl + 1 > sz) return -ENAMETOOLONG;
	for (int k = 0; k < nf - common; k++) { memcpy(buf + n, "../", 3); n += 3; }
	memcpy(buf + n, rest + 1, rl + 1);
	if (!rl && n) buf[n - 1] = '\0';   /* the target is a directory above: no trailing slash */
	return 0;
}

static int sysfs_pathlink_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	const char *t = in->priv;
	size_t l = t ? strlen(t) : 0;
	if (!t || !sz) return -ENOENT;
	if (l >= sz) return -ENAMETOOLONG;
	memcpy(buf, t, l + 1);
	return 0;
}
static vfs_iops_t sysfs_pathlink_iops = { .readlink = sysfs_pathlink_readlink };

/* A link in directory from to to, both paths below /sys: Linux's relative form */
vfs_inode_t *sysfs_link(const char *from, const char *to)
{
	char t[256];
	if (sysfs_relpath(from, to, t, sizeof t) != 0) return NULL;
	size_t l = strlen(t);
	char *s = kmalloc(l + 1);
	vfs_inode_t *in = s ? kmalloc(sizeof(*in)) : NULL;
	if (!in) { if (s) kfree(s); return NULL; }
	memcpy(s, t, l + 1);
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFLNK | 0777;
	in->nlink    = 1;
	in->refcount = 1;
	in->size     = l;
	in->iops     = &sysfs_pathlink_iops;
	in->priv     = s;
	return in;
}

static vfs_inode_t *sysfs_bus_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "pci") == 0) return sysfs_dir(&sysfs_pci_iops, -1);
	return sysfs_dev_lookup("/bus", name);
}
static int sysfs_bus_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx != 0) return after(sysfs_dev_readdir("/bus", idx - 1, out), idx, out);
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = 1;
	put_str(out->name, "pci"); out->name[3] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_pci_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "devices") == 0) return sysfs_dir(&sysfs_pcidev_iops, -1);
	/* the bus's drivers, as Linux lays a bus out (udev's subsystem scan up to
	 * v241 failed when the directory was missing) */
	if (strcmp(name, "drivers") == 0) return sysfs_dir(&sysfs_pcidrivers_iops, -1);
	return NULL;
}
static int sysfs_pci_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "devices", "drivers" };
	if (idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}
/* /sys/bus/pci/devices: a link per function into the tree, named 0000:BB:DD.F */
static int sysfs_pcidev_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	int bdf = pci_bdf_at((int)idx);
	if (bdf < 0) return -1;
	put_bdf(out->name, bdf);
	out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
	return 0;
}
/* a link from directory from to function bdf's directory */
static vfs_inode_t *pci_link_to(const char *from, int bdf)
{
	char p[256];
	return sysfs_pci_devpath(bdf, p, sizeof p) < 0 ? NULL : sysfs_link(from, p);
}
static vfs_inode_t *sysfs_pcidev_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	int bdf = parse_bdf(name);
	return bdf < 0 ? NULL : pci_link_to("/bus/pci/devices", bdf);
}

/* /sys/bus/pci/drivers/NAME: one directory per driver that took a function,
 * holding a link to each function it took. The first function a name is seen
 * on stands for it (dev = that function's index). */
static int pci_driver_first(int i)
{
	const char *nm = pci_func_driver(i);
	if (!nm) return 0;
	for (int j = 0; j < i; j++) {
		const char *o = pci_func_driver(j);
		if (o && strcmp(o, nm) == 0) return 0;
	}
	return 1;
}
static vfs_inode_t *sysfs_pcidrivers_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < pci_func_count(); i++)
		if (pci_driver_first(i) && strcmp(pci_func_driver(i), name) == 0) return sysfs_dir(&sysfs_pcidrv_iops, i);
	return NULL;
}
static int sysfs_pcidrivers_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	for (; (int)idx < pci_func_count(); idx++) {
		if (!pci_driver_first((int)idx)) continue;
		const char *nm = pci_func_driver((int)idx);
		out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		put_str(out->name, nm); out->name[strlen(nm)] = '\0';
		return 0;
	}
	return -1;
}
static const char *pcidrv_name(vfs_inode_t *dir)
{
	sysfs_priv_t *pr = dir->priv;
	return pr ? pci_func_driver(pr->dev) : NULL;
}
static vfs_inode_t *sysfs_pcidrv_lookup(vfs_inode_t *dir, const char *name)
{
	const char *nm = pcidrv_name(dir);
	int bdf = parse_bdf(name);
	const char *d = bdf < 0 ? NULL : pci_func_driver(pci_bdf_index(bdf));
	if (!nm || !d || strcmp(d, nm)) return NULL;
	char from[96];
	int n = put_str(from, "/bus/pci/drivers/");
	put_str(from + n, nm); from[n + strlen(nm)] = '\0';
	return pci_link_to(from, bdf);
}
static int sysfs_pcidrv_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	const char *nm = pcidrv_name(dir);
	for (; nm && (int)idx < pci_func_count(); idx++) {
		const char *d = pci_func_driver((int)idx);
		if (!d || strcmp(d, nm)) continue;
		put_bdf(out->name, pci_bdf_at((int)idx));
		out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
		return 0;
	}
	return -1;
}

static const struct { const char *name; int type; } pcidev_files[] = {
	{ "vendor", SF_PCI_VENDOR }, { "device", SF_PCI_DEVICE },
	{ "capabilities", SF_PCI_CAPS }, { "class", SF_PCI_CLASS }, { "revision", SF_PCI_REV },
	{ "subsystem_vendor", SF_PCI_SVENDOR }, { "subsystem_device", SF_PCI_SDEVICE },
	{ "config", SF_PCI_CONFIG }, { "resource", SF_PCI_RESOURCE }, { "irq", SF_PCI_IRQ },
	{ "enable", SF_PCI_ENABLE }, { "modalias", SF_PCI_MODALIAS }, { "uevent", SF_PCI_UEVENT },
	{ "boot_vga", SF_PCI_BOOTVGA },   /* last: a display's only (pcidev_nfiles) */
};

/* how many of pcidev_files a function has: boot_vga only on a VGA display, as on Linux */
static unsigned pcidev_nfiles(int bdf)
{
	unsigned nf = sizeof(pcidev_files) / sizeof(pcidev_files[0]);
	uint32_t cls = pci_read32((uint8_t)((bdf >> 8) & 0xff), (uint8_t)((bdf >> 3) & 0x1f), (uint8_t)(bdf & 7), 0x08) >> 8;
	return cls == 0x030000 ? nf : nf - 1;
}

/* What else a function's directory holds after its files: the subsystem and
 * driver links, the functions behind it when it is a bridge, and the class
 * devices it drives. Slot k of these: its name (NULL when absent here), its
 * mode, and for a function behind it that function. */
#define PCIFN_SUBSYS 0
#define PCIFN_DRIVER 1
#define PCIFN_DRM    2
#define PCIFN_NET    3
#define PCIFN_KIDS   4   /* then a slot per function, then the disks' directories */
static int pcifn_slot(int bdf, int k, uint32_t *mode, uint64_t *ino, char *name)
{
	static const char *const fixed[] = { "subsystem", "driver", "drm", "net" };
	int j = k - PCIFN_KIDS, me = pci_bdf_index(bdf), nf = pci_func_count();
	*ino = 0;
	*mode = k <= PCIFN_DRIVER ? S_IFLNK | 0777 : S_IFDIR | 0555;
	if (k < PCIFN_KIDS) {
		int has = k == PCIFN_SUBSYS || (k == PCIFN_DRIVER && pci_func_driver(me)) ||
		          (k == PCIFN_DRM && drm_sysfs_pci_bdf() == bdf) || (k == PCIFN_NET && net_on_pci(bdf + 1));
		if (has) { put_str(name, fixed[k]); name[strlen(fixed[k])] = '\0'; }
		return has;
	}
	if (j < nf) {
		if (me < 0 || pci_func_parent(j) != me) return 0;
		put_bdf(name, pci_bdf_at(j));
		return 1;
	}
	/* the disks' directories, then what the devices of kernel/device.c added (sound/) */
	vfs_dirent_t de;
	uint32_t at = (uint32_t)(j - nf), nb = 0;
	if (blk_path_readdir(bdf + 1, "", 0, at, &de)) {
		char dir[256];
		while (!blk_path_readdir(bdf + 1, "", 0, nb, &de)) nb++;
		if (sysfs_pci_devpath(bdf, dir, sizeof dir) < 0 || sysfs_dev_readdir(dir, at - nb, &de)) return -1;
		*mode = de.mode;
	}
	*ino = de.ino;
	memcpy(name, de.name, strlen(de.name) + 1);
	return 1;
}

static vfs_inode_t *sysfs_pcidev_entry_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int bdf = pr ? pr->dev : 0;
	unsigned nf = pcidev_nfiles(bdf);
	for (unsigned i = 0; i < nf; i++)
		if (strcmp(pcidev_files[i].name, name) == 0) {
			vfs_inode_t *in = pcidev_files[i].type == SF_PCI_UEVENT ? sysfs_file_rw(SF_PCI_UEVENT, bdf)
			                                                         : sysfs_file(pcidev_files[i].type, bdf);
			if (in && pcidev_files[i].type == SF_PCI_CONFIG) in->size = 256;   /* stat says how much, as Linux does */
			return in;
		}
	char me[256];
	if (sysfs_pci_devpath(bdf, me, sizeof me) < 0) return NULL;
	if (strcmp(name, "subsystem") == 0) return sysfs_link(me, "/bus/pci");
	const char *drv = pci_func_driver(pci_bdf_index(bdf));
	if (drv && strcmp(name, "driver") == 0) {
		char to[96];
		int n = put_str(to, "/bus/pci/drivers/");
		put_str(to + n, drv); to[n + strlen(drv)] = '\0';
		return sysfs_link(me, to);
	}
	if (strcmp(name, "drm") == 0 && drm_sysfs_pci_bdf() == bdf) return drm_sysfs_root("pci/drm");
	if (strcmp(name, "net") == 0 && net_on_pci(bdf + 1)) return sysfs_dir(&sysfs_netgrp_iops, bdf + 1);
	int kid = parse_bdf(name);
	if (kid >= 0 && pci_func_parent(pci_bdf_index(kid)) == pci_bdf_index(bdf))
		return sysfs_dir(&sysfs_pcidev_entry_iops, kid);
	vfs_inode_t *in = blk_path_lookup(bdf + 1, "", 0, name);   /* the way down to its disks */
	return in ? in : sysfs_dev_lookup(me, name);
}
static int sysfs_pcidev_entry_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	int bdf = pr ? pr->dev : 0;
	unsigned nf = pcidev_nfiles(bdf);
	if (idx < nf) {
		out->ino = 0; out->next_off = idx + 1;
		out->mode = pcidev_files[idx].type == SF_PCI_UEVENT ? S_IFREG | 0644 : S_IFREG | 0444;
		put_str(out->name, pcidev_files[idx].name);
		out->name[strlen(pcidev_files[idx].name)] = '\0';
		return 0;
	}
	for (uint32_t k = idx - nf; ; k++) {
		uint32_t mode;
		int r = pcifn_slot(bdf, (int)k, &mode, &out->ino, out->name);
		if (r < 0) return -1;
		if (!r) continue;
		out->mode = mode; out->next_off = nf + k + 1;
		return 0;
	}
}

/* /sys/devices/pci0000:BB: the functions on root bus BB (dev = BB) */
static int pci_on_root(int i, int bus)
{
	return pci_func_parent(i) < 0 && (pci_bdf_at(i) >> 8) == bus;
}
static vfs_inode_t *sysfs_pciroot_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int bdf = parse_bdf(name);
	if (strcmp(name, "uevent") == 0) return sysfs_file(0, -1);   /* empty, as Linux's */
	if (!pr || bdf < 0 || !pci_on_root(pci_bdf_index(bdf), pr->dev)) return NULL;
	return sysfs_dir(&sysfs_pcidev_entry_iops, bdf);
}
static int sysfs_pciroot_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	if (idx == 0) {
		out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = 1;
		put_str(out->name, "uevent"); out->name[6] = '\0';
		return 0;
	}
	for (; pr && (int)idx - 1 < pci_func_count(); idx++) {
		if (!pci_on_root((int)idx - 1, pr->dev)) continue;
		put_bdf(out->name, pci_bdf_at((int)idx - 1));
		out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		return 0;
	}
	return -1;
}
/* the root buses, each named by the first function found on it */
static int pci_root_first(int i)
{
	if (pci_func_parent(i) >= 0) return 0;
	for (int j = 0; j < i; j++)
		if (pci_on_root(j, pci_bdf_at(i) >> 8)) return 0;
	return 1;
}

/* ── /sys/class: net/ ────────────────────────────────────────── */
static vfs_inode_t *sysfs_class_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "net") == 0) return sysfs_dir(&sysfs_net_iops, -1);
	if (strcmp(name, "drm") == 0) return drm_sysfs_root("class/drm");
	if (strcmp(name, "block") == 0) return sysfs_dir(&sysfs_classblock_iops, -1);
	if (strcmp(name, "input") == 0) return input_sysfs_root("class/input");
	if (strcmp(name, "tty") == 0) return sysfs_dir(&sysfs_ttyclass_iops, -1);
	if (strcmp(name, "ieee80211") == 0) return sysfs_dir(&sysfs_phyclass_iops, -1);
	return sysfs_dev_lookup("/class", name);
}
static int sysfs_class_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	const char *names[] = { "net", "drm", "block", "input", "tty", "ieee80211" };
	const uint32_t n = sizeof names / sizeof names[0];
	if (idx >= n) return after(sysfs_dev_readdir("/class", idx - n, out), idx, out);
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}

/* ── /sys/class/tty: the console's terminals, as Linux names them ─
 * console (5:1), tty (5:0), tty0 (4:0, the foreground VT), tty1..tty63 (4:N),
 * ptmx (5:2), and the serial ports. console/active says which terminals the
 * kernel's console is on (console=, "tty0" without one) and tty0/active the
 * foreground VT. systemd's
 * getty generator reads console/active: unreadable, it took the machine for a
 * container and started console-getty beside getty@tty1, two logins reading
 * one terminal, each getting half the keys. */

/* the i'th terminal's name and number: the fixed ones, then the serial ports the
 * drivers found; NULL past the last */
static const char *sysfs_tty_at(int i, unsigned *maj, unsigned *min)
{
	static const struct { const char *name; uint8_t maj, min; } fixed[] = {
		{ "console", 5, 1 }, { "tty", 5, 0 }, { "ptmx", 5, 2 }, { "tty0", 4, 0 },
	};
	const int n = (int)(sizeof fixed / sizeof fixed[0]);
	if (i < 0) return NULL;
	if (i < n) {
		if (maj) *maj = fixed[i].maj;
		if (min) *min = fixed[i].min;
		return fixed[i].name;
	}
	if (i < n + FB_TTY_VTS) {
		int v = i - n + 1;
		if (maj) *maj = 4;
		if (min) *min = (unsigned)v;
		return tty_vt_name(v);
	}
	const uart_port_t *p = serial_port_nth(i - n - FB_TTY_VTS);
	if (!p) return NULL;
	if (maj) *maj = p->major;
	if (min) *min = p->minor;
	return p->name;
}

static int sysfs_tty_fill(int type, int i, char *tmp)
{
	unsigned maj, min;
	const char *name = sysfs_tty_at(i, &maj, &min);
	if (!name) return 0;
	int n = 0;
	if (type == SF_TTY_DEV) {
		n = put_u64(tmp, maj); tmp[n++] = ':';
		n += put_u64(tmp + n, min); tmp[n++] = '\n';
	} else if (type == SF_TTY_UEVENT) {
		n = put_str(tmp, "MAJOR="); n += put_u64(tmp + n, maj);
		n += put_str(tmp + n, "\nMINOR="); n += put_u64(tmp + n, min);
		n += put_str(tmp + n, "\nDEVNAME="); n += put_str(tmp + n, name);
		tmp[n++] = '\n';
	} else if (type == SF_TTY_ACTIVE) {
		/* the console's terminals, console= in its order; tty0/active names the VT in front */
		if (strcmp(name, "console") == 0) n = serial_consoles(tmp, 100);
		else { n = put_str(tmp, "tty"); n += put_u64(tmp + n, (uint64_t)fb_tty_active()); tmp[n++] = '\n'; }
	}
	return n;
}
static vfs_inode_t *sysfs_ttyhome_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	const char *t;
	for (int i = 0; (t = sysfs_tty_at(i, NULL, NULL)); i++)
		if (strcmp(name, t) == 0) return sysfs_dir(&sysfs_ttydev_iops, i);
	return NULL;
}
static void tty_home(int i, char *path)
{
	int n = put_str(path, "/devices/virtual/tty/");
	n += put_str(path + n, sysfs_tty_at(i, NULL, NULL));
	path[n] = '\0';
}
static vfs_inode_t *sysfs_ttyclass_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	char to[64];
	const char *t;
	for (int i = 0; (t = sysfs_tty_at(i, NULL, NULL)); i++) {
		if (strcmp(name, t)) continue;
		tty_home(i, to);
		return sysfs_link("/class/tty", to);
	}
	return NULL;
}
static int sysfs_ttyhome_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	const char *t = sysfs_tty_at((int)idx, NULL, NULL);
	if (!t) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, t); out->name[strlen(t)] = '\0';
	return 0;
}
static int sysfs_ttyclass_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	int r = sysfs_ttyhome_readdir(dir, idx, out);
	out->mode = S_IFLNK | 0777;
	return r;
}
static int tty_has_active(int i)
{
	const char *t = sysfs_tty_at(i, NULL, NULL);
	return t && (strcmp(t, "console") == 0 || strcmp(t, "tty0") == 0);
}
static vfs_inode_t *sysfs_ttydev_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int i = pr ? pr->dev : -1;
	if (!sysfs_tty_at(i, NULL, NULL)) return NULL;
	if (strcmp(name, "dev") == 0) return sysfs_file(SF_TTY_DEV, i);
	if (strcmp(name, "uevent") == 0) return sysfs_file_rw(SF_TTY_UEVENT, i);   /* udevadm trigger writes it */
	if (strcmp(name, "active") == 0 && tty_has_active(i)) return sysfs_file(SF_TTY_ACTIVE, i);
	if (strcmp(name, "subsystem") == 0) {
		char me[64];
		tty_home(i, me);
		return sysfs_link(me, "/class/tty");
	}
	return NULL;
}
static int sysfs_ttydev_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	int i = pr ? pr->dev : -1;
	static const char *const files[] = { "dev", "uevent", "subsystem", "active" };
	static const uint32_t modes[] = { S_IFREG | 0444, S_IFREG | 0644, S_IFLNK | 0777, S_IFREG | 0444 };
	uint32_t nf = tty_has_active(i) ? 4 : 3;
	if (idx >= nf) return -1;
	out->ino = 0; out->mode = modes[idx]; out->next_off = idx + 1;
	put_str(out->name, files[idx]); out->name[strlen(files[idx])] = '\0';
	return 0;
}

/* ── /sys/class/net: a link per netdev into /sys/devices ─────── */
static vfs_inode_t *net_link(const char *from, int i)
{
	char to[256];
	netdev_t *d = net_dev(i);
	return d && net_home(d, to, sizeof to) >= 0 ? sysfs_link(from, to) : NULL;
}
static vfs_inode_t *sysfs_net_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; ; i++) {
		netdev_t *d = net_dev(i);
		if (!d) break;
		if (strcmp(d->name, name) == 0) return net_link("/class/net", i);
	}
	return NULL;
}
static int sysfs_net_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	netdev_t *d = net_dev((int)idx);
	if (!d) return -1;
	out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
	put_str(out->name, d->name); out->name[strlen(d->name)] = '\0';
	return 0;
}

/* The netdevs with their directory in a net/ directory: those of PCI function
 * pci1 - 1, or with pci1 0 the virtual ones (/sys/devices/virtual/net) */
static vfs_inode_t *sysfs_netgrp_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	for (int i = 0; pr; i++) {
		netdev_t *d = net_dev(i);
		if (!d) break;
		if (d->sysfs_pci == pr->dev && strcmp(d->name, name) == 0) return sysfs_born_dir(&sysfs_netdev_iops, net_ifindex(d), d->born);
	}
	return NULL;
}
static int sysfs_netgrp_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	for (netdev_t *d; pr && (d = net_dev((int)idx)); idx++) {
		if (d->sysfs_pci != pr->dev) continue;
		out->ino = ino_born(d->born, 0); out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		put_str(out->name, d->name); out->name[strlen(d->name)] = '\0';
		return 0;
	}
	return -1;
}
static int net_on_pci(int pci1)
{
	for (int i = 0; net_dev(i); i++) if (net_dev(i)->sysfs_pci == pci1) return 1;
	return 0;
}

static vfs_inode_t *sysfs_netstat_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	for (unsigned i = 0; pr && i < NETSTAT_NFILES; i++)
		if (strcmp(netstat_files[i].name, name) == 0) return sysfs_file(SF_NET_STAT0 + (int)i, pr->dev);
	return NULL;
}
static int sysfs_netstat_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= NETSTAT_NFILES) return -1;
	out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	put_str(out->name, netstat_files[idx].name); out->name[strlen(netstat_files[idx].name)] = '\0';
	return 0;
}

/* ── a netdev's own directory ── */
static const struct { const char *name; int type; } netdev_files[] = {
	{ "address", SF_NET_ADDR }, { "mtu", SF_NET_MTU }, { "operstate", SF_NET_STATE },
	{ "ifindex", SF_NET_IFINDEX }, { "uevent", SF_NET_UEVENT }, { "subsystem", 0 }, { "device", 0 },
	{ "phy80211", 0 }, { "wireless", 0 }, { "statistics", 0 },
	{ "addr_assign_type", SF_NET_ZERO }, { "addr_len", SF_NET_ALEN }, { "broadcast", SF_NET_BCAST },
	{ "carrier", SF_NET_CARRIER }, { "dev_id", SF_NET_ZEROX }, { "dev_port", SF_NET_ZERO }, { "dormant", SF_NET_ZERO },
	{ "duplex", SF_NET_DUPLEX }, { "speed", SF_NET_SPEED }, { "flags", SF_NET_FLAGS }, { "iflink", SF_NET_IFINDEX },
	{ "link_mode", SF_NET_ZERO }, { "tx_queue_len", SF_NET_TXQLEN }, { "type", SF_NET_TYPE },
	{ "name_assign_type", SF_NET_NAMEBY },
};
#define NETDEV_NFILES (sizeof(netdev_files) / sizeof(netdev_files[0]))
static vfs_inode_t *sysfs_netdev_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int dev = pr ? pr->dev : 0;
	netdev_t *d = net_dev_by_index(current_net_ns(), dev);
	char me[256], to[256];
	if (!d || net_home(d, me, sizeof me) < 0) return NULL;
	if (strcmp(name, "subsystem") == 0) return sysfs_link(me, "/class/net");
	/* device: the PCI function it is, as Linux (a virtual one has none) */
	if (strcmp(name, "device") == 0)
		return d->sysfs_pci && sysfs_pci_devpath(d->sysfs_pci - 1, to, sizeof to) >= 0 ? sysfs_link(me, to) : NULL;
	if (strcmp(name, "uevent") == 0) return sysfs_file_rw(SF_NET_UEVENT, dev);
	/* a Wi-Fi interface: its radio, and the wireless/ directory Linux has
	 * (NetworkManager and udev tell Wi-Fi from Ethernet by these) */
	if (d->wif && strcmp(name, "phy80211") == 0) {
		char ph[64];
		int k = put_str(ph, "/devices/virtual/ieee80211/");
		k += put_str(ph + k, d->wif->phy->name);
		ph[k] = '\0';
		return sysfs_link(me, ph);
	}
	if (strcmp(name, "statistics") == 0) return sysfs_dir(&sysfs_netstat_iops, dev);
	if (d->wif && strcmp(name, "wireless") == 0) return sysfs_dir(&sysfs_empty_iops, -1);
	for (unsigned i = 0; i < NETDEV_NFILES; i++)
		if (netdev_files[i].type && strcmp(netdev_files[i].name, name) == 0)
			return sysfs_file(netdev_files[i].type, dev);
	return NULL;
}
static int sysfs_netdev_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	netdev_t *d = pr ? net_dev_by_index(current_net_ns(), pr->dev) : NULL;
	for (;; idx++) {   /* device: on PCI only; phy80211, wireless: Wi-Fi only */
		if (idx >= NETDEV_NFILES) return -1;
		const char *nm = netdev_files[idx].name;
		if (strcmp(nm, "device") == 0 && !(d && d->sysfs_pci)) continue;
		if ((strcmp(nm, "phy80211") == 0 || strcmp(nm, "wireless") == 0) && !(d && d->wif)) continue;
		break;
	}
	int t = netdev_files[idx].type;
	out->ino = 0; out->next_off = idx + 1;
	out->mode = !t ? S_IFLNK | 0777 : t == SF_NET_UEVENT ? S_IFREG | 0644 : S_IFREG | 0444;
	if (strcmp(netdev_files[idx].name, "wireless") == 0 || strcmp(netdev_files[idx].name, "statistics") == 0) out->mode = S_IFDIR | 0555;
	put_str(out->name, netdev_files[idx].name);
	out->name[strlen(netdev_files[idx].name)] = '\0';
	return 0;
}

/* ── the Wi-Fi radios: /sys/class/ieee80211/phyN, links to their directories
 * in /sys/devices/virtual/ieee80211 (index, name, macaddress, subsystem) ── */
static int phy_by_name(const char *name)
{
	for (int i = 0; wiphy_get(i); i++)
		if (strcmp(wiphy_get(i)->name, name) == 0) return i;
	return -1;
}
static int phy_dirent(uint32_t idx, vfs_dirent_t *out, uint32_t mode)
{
	wiphy_t *w = wiphy_get((int)idx);
	if (!w) return -1;
	out->ino = 0; out->mode = mode; out->next_off = idx + 1;
	put_str(out->name, w->name); out->name[strlen(w->name)] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_phyclass_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	char to[64];
	int i = phy_by_name(name);
	if (i < 0) return NULL;
	int k = put_str(to, "/devices/virtual/ieee80211/");
	k += put_str(to + k, name);
	to[k] = '\0';
	return sysfs_link("/class/ieee80211", to);
}
static int sysfs_phyclass_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	return phy_dirent(idx, out, S_IFLNK | 0777);
}
static vfs_inode_t *sysfs_phyhome_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	int i = phy_by_name(name);
	return i < 0 ? NULL : sysfs_dir(&sysfs_phy_iops, i);
}
static int sysfs_phyhome_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	return phy_dirent(idx, out, S_IFDIR | 0555);
}
static const struct { const char *name; int type; } phy_files[] = {
	{ "index", SF_PHY_INDEX }, { "name", SF_PHY_NAME }, { "macaddress", SF_PHY_ADDR }, { "subsystem", 0 },
};
static vfs_inode_t *sysfs_phy_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	wiphy_t *w = pr ? wiphy_get(pr->dev) : NULL;
	if (!w) return NULL;
	if (strcmp(name, "subsystem") == 0) {
		char me[64];
		int k = put_str(me, "/devices/virtual/ieee80211/");
		k += put_str(me + k, w->name);
		me[k] = '\0';
		return sysfs_link(me, "/class/ieee80211");
	}
	for (unsigned i = 0; i < sizeof phy_files / sizeof phy_files[0]; i++)
		if (phy_files[i].type && strcmp(phy_files[i].name, name) == 0) return sysfs_file(phy_files[i].type, pr->dev);
	return NULL;
}
static int sysfs_phy_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= sizeof phy_files / sizeof phy_files[0]) return -1;
	out->ino = 0; out->next_off = idx + 1;
	out->mode = phy_files[idx].type ? S_IFREG | 0444 : S_IFLNK | 0777;
	put_str(out->name, phy_files[idx].name); out->name[strlen(phy_files[idx].name)] = '\0';
	return 0;
}

/* ── /sys/block: a link per disk into /sys/devices ───────────── */
/* /sys/block: the whole disks, as Linux's; a partition is a directory in its
 * disk's (sda/sda1) and a link in /sys/class/block, which lsblk walks for the tree */
static int block_index_of(block_device_t *parent, const char *name)
{
	int cnt = block_device_count();
	for (int i = 0; i < cnt; i++) {
		block_device_t *b = block_device_get(i);
		if (b && !b->gone && b->parent == parent && strcmp(b->name, name) == 0) return i;
	}
	return -1;
}
/* the next device at or after *idx whose disk is parent; -1 when none */
static int block_next_child(block_device_t *parent, uint32_t *idx)
{
	for (; (int)*idx < block_device_count(); (*idx)++) {
		block_device_t *b = block_device_get((int)*idx);
		if (b && !b->gone && b->parent == parent) return (int)*idx;
	}
	return -1;
}
/* a link in directory from to block device i's directory */
static vfs_inode_t *blk_link(const char *from, int i)
{
	char to[256];
	block_device_t *b = block_device_get(i);
	return b && blk_home(b, to, sizeof to) >= 0 ? sysfs_link(from, to) : NULL;
}
static vfs_inode_t *sysfs_block_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	int i = block_index_of(NULL, name);
	return i < 0 ? NULL : blk_link("/block", i);
}
static int sysfs_block_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	int i = block_next_child(NULL, &idx);
	if (i < 0) return -1;
	block_device_t *b = block_device_get(i);
	out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
	put_str(out->name, b->name); out->name[strlen(b->name)] = '\0';
	return 0;
}
/* ── the directories between a disk's PCI function and the disk ──
 * A driver names them (block_device_t.sysfs_dir): for disk "sda" with
 * "ata1/host0/target0:0:0/0:0:0:0/block" the function's directory holds ata1,
 * that holds host0, and so on down to block/sda. A directory here is a prefix
 * of some disk's sysfs_dir: dev is that disk, type the prefix's length. What it
 * holds: the next name of each disk below it, and the disks whose sysfs_dir it
 * is, each name once. */
static int blk_on(const block_device_t *b, int pci1)
{
	return b && !b->parent && pci1 && b->sysfs_pci == pci1;
}
/* disk b against prefix pre (plen bytes): 2 its directory is pre, 1 below it
 * (*nc, *nl: the next name), 0 elsewhere */
static int blk_below(const block_device_t *b, const char *pre, int plen, const char **nc, int *nl)
{
	const char *d = b->sysfs_dir;
	int dl = (int)strlen(d);
	if (dl < plen || strncmp(d, pre, (size_t)plen)) return 0;
	if (dl == plen) return 2;
	if (plen && d[plen] != '/') return 0;
	*nc = d + plen + (plen ? 1 : 0);
	const char *e = strchr(*nc, '/');
	*nl = e ? (int)(e - *nc) : (int)strlen(*nc);
	return 1;
}
/* What disk i shows below the prefix: its next name or (*disk = 1) its own
 * name. 0 when it shows nothing there. */
static int blk_shows(int i, int pci1, const char *pre, int plen, const char **nm, int *nl, int *disk)
{
	block_device_t *b = block_device_get(i);
	if (!blk_on(b, pci1)) return 0;
	int w = blk_below(b, pre, plen, nm, nl);
	if (w == 2) { *nm = b->name; *nl = (int)strlen(b->name); }
	*disk = w == 2;
	return w;
}
/* The k-th distinct name below the prefix (k from 0): the disk that shows it
 * first, or -1 past the end. A name shown by an earlier disk is not counted again. */
static int blk_nth(int pci1, const char *pre, int plen, uint32_t k, const char **nm, int *nl, int *disk)
{
	int cnt = block_device_count();
	for (int i = 0; i < cnt; i++) {
		if (!blk_shows(i, pci1, pre, plen, nm, nl, disk)) continue;
		int seen = 0;
		for (int j = 0; j < i && !seen; j++) {
			const char *m; int ml, dk;
			seen = blk_shows(j, pci1, pre, plen, &m, &ml, &dk) && ml == *nl && !strncmp(m, *nm, (size_t)ml);
		}
		if (!seen && k-- == 0) return i;
	}
	return -1;
}
/* The number of what disk i shows below the prefix: its own directory, or the one
 * its sysfs_dir names up to there, which is there because of it */
static uint64_t blk_shown_ino(int i, const char *nm, int nl, int disk)
{
	const block_device_t *b = block_device_get(i);
	uint64_t own = ino_born(b->born, 0);
	return disk ? own : ino_in(own, b->sysfs_dir, (size_t)(nm - b->sysfs_dir) + (size_t)nl);
}
/* name below the prefix: a disk's directory or a deeper one; NULL if none */
static vfs_inode_t *blk_path_lookup(int pci1, const char *pre, int plen, const char *name)
{
	int cnt = block_device_count();
	for (int i = 0; i < cnt; i++) {
		const char *m; int ml, dk;
		if (!blk_shows(i, pci1, pre, plen, &m, &ml, &dk) || (int)strlen(name) != ml || strncmp(m, name, (size_t)ml)) continue;
		vfs_inode_t *in = sysfs_dir(dk ? &sysfs_blockdev_iops : &sysfs_blkpath_iops, i);
		if (in) in->ino = blk_shown_ino(i, m, ml, dk);
		if (in && in->priv && !dk) ((sysfs_priv_t *)in->priv)->type = (int)(m - block_device_get(i)->sysfs_dir) + ml;
		return in;
	}
	return NULL;
}
static int blk_path_readdir(int pci1, const char *pre, int plen, uint32_t k, vfs_dirent_t *out)
{
	const char *m; int ml, dk;
	int i = blk_nth(pci1, pre, plen, k, &m, &ml, &dk);
	if (i < 0) return -1;
	memcpy(out->name, m, (size_t)ml); out->name[ml] = '\0';
	out->ino = blk_shown_ino(i, m, ml, dk); out->mode = S_IFDIR | 0555;
	return 0;
}
static vfs_inode_t *sysfs_blkpath_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	block_device_t *b = pr ? block_device_get(pr->dev) : NULL;
	return b ? blk_path_lookup(b->sysfs_pci, b->sysfs_dir, pr->type, name) : NULL;
}
static int sysfs_blkpath_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	block_device_t *b = pr ? block_device_get(pr->dev) : NULL;
	if (!b || blk_path_readdir(b->sysfs_pci, b->sysfs_dir, pr->type, idx, out)) return -1;
	out->next_off = idx + 1;
	return 0;
}

/* /sys/devices/virtual/block: the disks no driver placed on a device (loop,
 * zram, a RAM disk), as Linux keeps its virtual ones */
static vfs_inode_t *sysfs_vblock_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	int i = block_index_of(NULL, name);
	return i < 0 || block_device_get(i)->sysfs_pci ? NULL : sysfs_born_dir(&sysfs_blockdev_iops, i, block_device_get(i)->born);
}
static int sysfs_vblock_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	for (int i; (i = block_next_child(NULL, &idx)) >= 0; idx++) {
		block_device_t *b = block_device_get(i);
		if (b->sysfs_pci) continue;
		out->ino = ino_born(b->born, 0); out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		put_str(out->name, b->name); out->name[strlen(b->name)] = '\0';
		return 0;
	}
	return -1;
}

/* /sys/devices/virtual: Linux's devices on no bus; drivers/input/input_sysfs.c
 * owns the directory and lists input/ first, then these */
static const char *const virtual_names[] = { "block", "net", "ieee80211", "tty" };
vfs_inode_t *sysfs_virtual_lookup(const char *name)
{
	if (strcmp(name, "block") == 0) return sysfs_dir(&sysfs_vblock_iops, -1);
	if (strcmp(name, "net") == 0)   return sysfs_dir(&sysfs_netgrp_iops, 0);
	if (strcmp(name, "ieee80211") == 0) return sysfs_dir(&sysfs_phyhome_iops, -1);
	if (strcmp(name, "tty") == 0) return sysfs_dir(&sysfs_ttyhome_iops, -1);
	return sysfs_dev_lookup("/devices/virtual", name);
}
int sysfs_virtual_readdir(uint32_t idx, vfs_dirent_t *out)
{
	if (idx >= 4) return sysfs_dev_readdir("/devices/virtual", idx - 4, out);
	out->ino = 0; out->mode = S_IFDIR | 0555;
	put_str(out->name, virtual_names[idx]); out->name[strlen(virtual_names[idx])] = '\0';
	return 0;
}

/* /sys/block/loopN/loop/: Linux's loop_attrs (drivers/block/loop.c), present
 * only while a file is bound (loop_sysfs_init / loop_sysfs_exit) */
static const char *loop_attr_names[SF_LOOP_N] = { "backing_file", "offset", "sizelimit",
                                                  "autoclear", "partscan", "dio" };

static int loop_dir_present(int d)
{
	char t[32];
	return loop_attr(block_device_get(d), LOOP_ATTR_OFFSET, t, sizeof(t)) >= 0;
}
static vfs_inode_t *sysfs_loopdir_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int d = pr ? pr->dev : 0;
	if (!loop_dir_present(d)) return NULL;
	for (int i = 0; i < SF_LOOP_N; i++)
		if (strcmp(name, loop_attr_names[i]) == 0) return sysfs_file(SF_LOOP0 + i, d);
	return NULL;
}
static int sysfs_loopdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	if (idx >= SF_LOOP_N || !loop_dir_present(pr ? pr->dev : 0)) return -1;
	out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	put_str(out->name, loop_attr_names[idx]); out->name[strlen(loop_attr_names[idx])] = '\0';
	return 0;
}

/* The driver's own files in the device's directory, or in the one it names */
static vfs_inode_t *blk_attr_file(int d, const char *name)
{
	for (int i = 0; i < BLOCK_ATTR_MAX; i++) {
		const block_attr_t *a = blk_attr(d, i);
		if (!a) break;
		if (strcmp(name, a->name) != 0) continue;
		vfs_inode_t *in = sysfs_file(SF_BLKATTR0 + i, d);
		if (in) in->mode = S_IFREG | a->mode;
		return in;
	}
	return NULL;
}
static int blk_attr_list(int d, int i, uint32_t idx, vfs_dirent_t *out)
{
	const block_attr_t *a = i < BLOCK_ATTR_MAX ? blk_attr(d, i) : NULL;
	if (!a) return -1;
	out->ino = 0; out->mode = S_IFREG | a->mode; out->next_off = idx + 1;
	put_str(out->name, a->name); out->name[strlen(a->name)] = '\0';
	return 0;
}
static vfs_inode_t *sysfs_attrdir_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	return pr ? blk_attr_file(pr->dev, name) : NULL;
}
static int sysfs_attrdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	return pr ? blk_attr_list(pr->dev, (int)idx, idx, out) : -1;
}

/* slaves/ and holders/ of a disk or partition: links to the devices its storage
 * is on, and to those whose storage it is (Documentation/ABI/stable/sysfs-block).
 * lsblk draws its tree by them. */
static int blk_lies_on(block_device_t *up, const block_device_t *low)
{
	block_device_t *l;
	if (!up || up->gone || !up->lists_lower || !up->lower) return 0;
	for (int i = 0; (l = up->lower(up, i)); i++) if (l == low) return 1;
	return 0;
}
/* does device i belong in dir of device d */
static int blk_related(int d, int i, int slaves)
{
	block_device_t *me = block_device_get(d), *o = block_device_get(i);
	if (!me || !o || me->gone || o->gone) return 0;
	return slaves ? blk_lies_on(me, o) : blk_lies_on(o, me);
}
static vfs_inode_t *blk_related_lookup(vfs_inode_t *dir, const char *name, int slaves)
{
	sysfs_priv_t *pr = dir->priv;
	char from[256];
	int cnt = block_device_count(), n = pr && block_device_get(pr->dev) ? blk_home(block_device_get(pr->dev), from, sizeof from - 9) : -1;
	if (n < 0) return NULL;
	put_str(from + n, slaves ? "/slaves" : "/holders");
	from[n + (slaves ? 7 : 8)] = '\0';
	for (int i = 0; i < cnt; i++)
		if (blk_related(pr->dev, i, slaves) && strcmp(block_device_get(i)->name, name) == 0) return blk_link(from, i);
	return NULL;
}
static int blk_related_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out, int slaves)
{
	sysfs_priv_t *pr = dir->priv;
	for (int cnt = block_device_count(); pr && (int)idx < cnt; idx++) {
		if (!blk_related(pr->dev, (int)idx, slaves)) continue;
		block_device_t *b = block_device_get((int)idx);
		out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
		put_str(out->name, b->name); out->name[strlen(b->name)] = '\0';
		return 0;
	}
	return -1;
}
static vfs_inode_t *sysfs_slaves_lookup(vfs_inode_t *dir, const char *name)  { return blk_related_lookup(dir, name, 1); }
static vfs_inode_t *sysfs_holders_lookup(vfs_inode_t *dir, const char *name) { return blk_related_lookup(dir, name, 0); }
static int sysfs_slaves_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)  { return blk_related_readdir(dir, idx, out, 1); }
static int sysfs_holders_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out) { return blk_related_readdir(dir, idx, out, 0); }

static vfs_inode_t *sysfs_queuedir_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int d = pr ? pr->dev : 0;
	for (int i = 0; i < SF_BLKQ_N; i++)
		if (strcmp(name, blkq_names[i]) == 0) return sysfs_file(SF_BLKQ0 + i, d);
	return NULL;
}
static int sysfs_queuedir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= SF_BLKQ_N) return -1;
	out->ino = 0; out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	put_str(out->name, blkq_names[idx]); out->name[strlen(blkq_names[idx])] = '\0';
	return 0;
}

/* A disk's or partition's subsystem link (class/block), and a disk's device
 * link: the device it hangs off, the directory above its own with the "block"
 * Linux puts between a bus device and its disks left out (sda/device is
 * .../0:0:0:0; nvme0n1/device is .../nvme/nvme0). A virtual disk has none. */
static vfs_inode_t *blk_dev_link(const block_device_t *b, const char *name)
{
	char me[256], to[256];
	if (blk_home(b, me, sizeof me) < 0) return NULL;
	if (name[0] == 's') return sysfs_link(me, "/class/block");
	if (b->parent || !b->sysfs_pci) return NULL;
	memcpy(to, me, sizeof to);
	*strrchr(to, '/') = '\0';
	size_t l = strlen(to);
	if (l > 6 && strcmp(to + l - 6, "/block") == 0 && b->sysfs_dir[0]) to[l - 6] = '\0';
	return sysfs_link(me, to);
}

static vfs_inode_t *sysfs_blockdev_lookup(vfs_inode_t *dir, const char *name)
{
	sysfs_priv_t *pr = dir->priv;
	int d = pr ? pr->dev : 0;
	if (strcmp(name, "size") == 0) return sysfs_file(SF_BLK_SIZE, d);
	if (strcmp(name, "stat") == 0) return sysfs_file(SF_BLK_STAT, d);
	if (strcmp(name, "ro") == 0) return sysfs_file(SF_BLK_RO, d);
	if (strcmp(name, "ro_denied") == 0) return sysfs_file(SF_BLK_RO_DENIED, d);
	if (strcmp(name, "id") == 0) return sysfs_file(SF_BLK_ID, d);
	if (strcmp(name, "dev") == 0 && block_device_get(d) && block_device_get(d)->devno)
		return sysfs_file(SF_BLK_DEV, d);
	block_device_t *self = block_device_get(d);
	if (strcmp(name, "uevent") == 0 && self) return sysfs_file_rw(SF_BLK_UEVENT, d);
	if ((strcmp(name, "subsystem") == 0 || strcmp(name, "device") == 0) && self) return blk_dev_link(self, name);
	if (self && !self->parent && strcmp(name, "io-timeout-fail") == 0) return sysfs_file_rw(SF_BLK_IOFAIL, d);
	if (self && self->parent && strcmp(name, "partition") == 0) return sysfs_file(SF_BLK_PARTNO, d);
	if (self && self->parent && strcmp(name, "start") == 0) return sysfs_file(SF_BLK_START, d);
	if (self && !self->parent) {   /* a disk's own numbers, and its partitions */
		int c = disk_num_of(name);
		if (c >= 0) return sysfs_file(SF_DISK0 + c, d);
		c = block_index_of(self, name);
		if (c >= 0) return sysfs_born_dir(&sysfs_blockdev_iops, c, block_device_get(c)->born);
	}
	if (strcmp(name, "loop") == 0 && loop_dir_present(d)) return sysfs_dir(&sysfs_loopdir_iops, d);
	/* a disk's queue, not a partition's, as Linux */
	if (strcmp(name, "queue") == 0 && self && !self->parent) return sysfs_dir(&sysfs_queuedir_iops, d);
	if (self && strcmp(name, "holders") == 0) return sysfs_dir(&sysfs_holders_iops, d);
	if (self && !self->parent && strcmp(name, "slaves") == 0) return sysfs_dir(&sysfs_slaves_iops, d);
	/* the driver's own (zram's disksize, a mapped disk's dm/name) */
	if (self && self->attr_dir) return strcmp(name, self->attr_dir) == 0 ? sysfs_dir(&sysfs_attrdir_iops, d) : NULL;
	return blk_attr_file(d, name);
}
/* what a listing shows, Linux's names first; ro_denied and id are Ranix's own */
static const char *blockdev_files[] = { "size", "stat", "ro", "dev", "uevent", "subsystem", "device", "loop", "queue",
                                        "partition", "start", "range", "ext_range", "partscan", "removable", "diskseq",
                                        "ro_denied", "id", "io-timeout-fail", "holders", "slaves" };
#define BLOCKDEV_NFILES (sizeof(blockdev_files) / sizeof(blockdev_files[0]))
static int sysfs_blockdev_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	sysfs_priv_t *pr = dir->priv;
	int d = pr ? pr->dev : 0;
	block_device_t *b = block_device_get(d);
	for (; idx < BLOCKDEV_NFILES; idx++) {   /* skip what this device has not */
		const char *nm = blockdev_files[idx];
		if (!strcmp(nm, "dev") && !(b && b->devno)) continue;
		if (!strcmp(nm, "device") && !(b && !b->parent && b->sysfs_pci)) continue;
		if (!strcmp(nm, "loop") && !loop_dir_present(d)) continue;
		if ((!strcmp(nm, "queue") || !strcmp(nm, "slaves")) && !(b && !b->parent)) continue;
		if ((!strcmp(nm, "partition") || !strcmp(nm, "start")) && !(b && b->parent)) continue;
		if ((!strcmp(nm, "io-timeout-fail") || disk_num_of(nm) >= 0) && !(b && !b->parent)) continue;
		out->ino = 0;
		out->mode = !strcmp(nm, "loop") || !strcmp(nm, "queue") || !strcmp(nm, "slaves") || !strcmp(nm, "holders") ? S_IFDIR | 0555
		          : !strcmp(nm, "subsystem") || !strcmp(nm, "device") ? S_IFLNK | 0777
		          : !strcmp(nm, "uevent") || !strcmp(nm, "io-timeout-fail") ? S_IFREG | 0644 : S_IFREG | 0444;
		out->next_off = idx + 1;
		put_str(out->name, nm); out->name[strlen(nm)] = '\0';
		return 0;
	}
	/* then the driver's own files, and after room for all of those the disk's partitions */
	if (b && b->attr_dir && idx == BLOCKDEV_NFILES) {
		out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		put_str(out->name, b->attr_dir); out->name[strlen(b->attr_dir)] = '\0';
		return 0;
	}
	if (!(b && b->attr_dir) && blk_attr_list(d, (int)(idx - BLOCKDEV_NFILES), idx, out) == 0) return 0;
	if (!b || b->parent) return -1;
	const uint32_t parts = BLOCKDEV_NFILES + BLOCK_ATTR_MAX;
	uint32_t j = idx < parts ? 0 : idx - parts;
	int c = block_next_child(b, &j);
	if (c < 0) return -1;
	block_device_t *p = block_device_get(c);
	out->ino = ino_born(p->born, 0); out->mode = S_IFDIR | 0555; out->next_off = parts + j + 1;
	put_str(out->name, p->name); out->name[strlen(p->name)] = '\0';
	return 0;
}

/* ── /sys/dev: block/MAJ:MIN and char/MAJ:MIN, a link to each device with a number ──
 * Linux's /sys/dev/block (drivers/base/core.c, device_create_sys_dev_entry):
 * util-linux (losetup -a, lsblk), udev and libblkid find a device's sysfs
 * directory from its st_rdev here. */
static vfs_inode_t *sysfs_devroot_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "block") == 0) return sysfs_dir(&sysfs_devblock_iops, -1);
	if (strcmp(name, "char") == 0) return sysfs_dir(&sysfs_devchar_iops, -1);
	return NULL;
}
static int sysfs_devroot_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "block", "char" };
	if (idx >= 2) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0';
	return 0;
}

/* "MAJ:MIN" of block device i, or 0 when it has no number (kernel only) */
static int devblock_name(int i, char *o)
{
	block_device_t *b = block_device_get(i);
	if (!b || !b->devno || b->gone) return 0;
	int n = put_u64(o, b->devno >> 8);
	o[n++] = ':';
	n += put_u64(o + n, b->devno & 0xff);
	o[n] = '\0';
	return n;
}
static vfs_inode_t *sysfs_devblock_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	char t[24];
	int cnt = block_device_count();
	for (int i = 0; i < cnt; i++) {
		if (!devblock_name(i, t) || strcmp(t, name)) continue;
		return blk_link("/dev/block", i);
	}
	return NULL;
}
static int sysfs_devblock_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	for (; (int)idx < block_device_count(); idx++) {
		if (!devblock_name((int)idx, out->name)) continue;
		out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
		return 0;
	}
	return -1;
}
/* "MAJ:MIN" of terminal i, or 0 past the last */
static int devchar_tty_name(int i, char *o)
{
	unsigned maj, min;
	if (!sysfs_tty_at(i, &maj, &min)) return 0;
	int n = put_u64(o, maj);
	o[n++] = ':';
	n += put_u64(o + n, min);
	o[n] = '\0';
	return n;
}
/* /sys/dev/char: the terminals, then what DRM and the input nodes list. systemd
 * looks for each of its devices here again on a daemon-reload: without ttyS0's
 * number the device was gone to it, and serial-getty@ttyS0 with it, so installing
 * a package ended the login on the serial line. */
static vfs_inode_t *sysfs_devchar_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	char t[64];
	for (int i = 0; devchar_tty_name(i, t); i++) {
		if (strcmp(t, name)) continue;
		tty_home(i, t);
		return sysfs_link("/dev/char", t);
	}
	vfs_inode_t *rest = drm_sysfs_root("dev/char");
	if (!rest) return NULL;
	vfs_inode_t *in = rest->iops->lookup(rest, name);
	vfs_inode_free(rest);
	return in;
}
static int sysfs_devchar_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (devchar_tty_name((int)idx, out->name)) {
		out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
		return 0;
	}
	uint32_t ttys = 0;
	while (sysfs_tty_at((int)ttys, NULL, NULL)) ttys++;
	vfs_inode_t *rest = drm_sysfs_root("dev/char");
	if (!rest) return -1;
	int r = rest->iops->readdir(rest, idx - ttys, out);
	vfs_inode_free(rest);
	if (r == 0) out->next_off = idx + 1;
	return r;
}
/* /sys/class/block: every disk and partition by name */
static vfs_inode_t *sysfs_classblock_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	int cnt = block_device_count();
	for (int i = 0; i < cnt; i++) {
		block_device_t *b = block_device_get(i);
		if (b && !b->gone && strcmp(b->name, name) == 0) return blk_link("/class/block", i);
	}
	return NULL;
}
static int sysfs_classblock_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	block_device_t *b = NULL;
	for (; (int)idx < block_device_count(); idx++)
		if ((b = block_device_get((int)idx)) && !b->gone) break;
	if (!b || (int)idx >= block_device_count()) return -1;
	out->ino = 0; out->mode = S_IFLNK | 0777; out->next_off = idx + 1;
	put_str(out->name, b->name); out->name[strlen(b->name)] = '\0';
	return 0;
}

/* ── /sys/devices/system/cpu/{online,possible} ───────────────── */
static vfs_inode_t *sysfs_devices_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "system") == 0) return sysfs_dir(&sysfs_system_iops, -1);
	if (strcmp(name, "virtual") == 0) return input_sysfs_root("devices/virtual");
	if (strcmp(name, "platform") == 0) return drm_sysfs_root("devices/platform");
	/* pci0000:BB, a root bus of the PCI tree */
	if (strlen(name) == 10 && memcmp(name, "pci0000:", 8) == 0 && sysfs_hexv(name[8]) >= 0 && sysfs_hexv(name[9]) >= 0) {
		int bus = sysfs_hexv(name[8]) << 4 | sysfs_hexv(name[9]);
		for (int i = 0; i < pci_func_count(); i++)
			if (pci_root_first(i) && pci_bdf_at(i) >> 8 == bus) return sysfs_dir(&sysfs_pciroot_iops, bus);
	}
	return sysfs_dev_lookup("/devices", name);
}
static int sysfs_devices_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "system", "virtual", "platform" };
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	if (idx == 2 && !drm_sysfs_platform()) idx++;   /* platform: only a display stands there */
	if (idx < 3) { put_str(out->name, names[idx]); out->name[strlen(names[idx])] = '\0'; out->next_off = idx + 1; return 0; }
	for (; (int)idx - 3 < pci_func_count(); idx++) {   /* then the PCI root buses */
		if (!pci_root_first((int)idx - 3)) continue;
		int n = put_str(out->name, "pci0000:");
		n += put_hex(out->name + n, (uint64_t)(pci_bdf_at((int)idx - 3) >> 8), 2, 0);
		out->name[n] = '\0'; out->next_off = idx + 1;
		return 0;
	}
	return after(sysfs_dev_readdir("/devices", idx - 3 - (uint32_t)pci_func_count(), out), idx, out);
}
static vfs_inode_t *sysfs_system_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "cpu") == 0) return sysfs_dir(&sysfs_cpu_iops, -1);
	return NULL;
}
static int sysfs_system_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx != 0) return -1;
	out->ino = 0; out->mode = S_IFDIR | 0555; out->next_off = 1;
	put_str(out->name, "cpu"); out->name[3] = '\0';
	return 0;
}
static const struct { const char *name; int type; } cpu_files[] = {
	{ "online", SF_CPU_ONLINE }, { "possible", SF_CPU_POSSIBLE },
};
/* cpu0, cpu1, ...: programs count CPUs by these directories (stress-ng, lscpu) */
static vfs_inode_t *sysfs_cpun_lookup(vfs_inode_t *dir, const char *name) { (void)dir; (void)name; return NULL; }
static int sysfs_cpun_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out) { (void)dir; (void)idx; (void)out; return -1; }
INO_DIR_IOPS(sysfs_cpun_iops, sysfs_cpun_lookup, sysfs_cpun_readdir);

static vfs_inode_t *sysfs_cpu_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (unsigned i = 0; i < 2; i++)
		if (strcmp(cpu_files[i].name, name) == 0) return sysfs_file(cpu_files[i].type, -1);
	if (name[0] == 'c' && name[1] == 'p' && name[2] == 'u' && name[3] >= '0' && name[3] <= '9') {
		int n = 0;
		for (const char *c = name + 3; *c; c++) {
			if (*c < '0' || *c > '9') return NULL;
			n = n * 10 + (*c - '0');
		}
		if (n < smp_ncpus) return sysfs_dir(&sysfs_cpun_iops, n);
	}
	return NULL;
}
static int sysfs_cpu_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2 + (uint32_t)smp_ncpus) return -1;
	out->ino = 0; out->next_off = idx + 1;
	if (idx >= 2) {
		uint32_t n = idx - 2, k = 3;
		out->mode = S_IFDIR | 0555;
		put_str(out->name, "cpu");
		if (n >= 100) out->name[k++] = (char)('0' + n / 100);
		if (n >= 10) out->name[k++] = (char)('0' + n / 10 % 10);
		out->name[k++] = (char)('0' + n % 10);
		out->name[k] = '\0';
		return 0;
	}
	out->mode = S_IFREG | 0444;
	put_str(out->name, cpu_files[idx].name); out->name[strlen(cpu_files[idx].name)] = '\0';
	return 0;
}

INO_DIR_IOPS(sysfs_root_iops, sysfs_root_lookup, sysfs_root_readdir);
INO_DIR_IOPS(sysfs_kernel_iops, sysfs_kernel_lookup, sysfs_kernel_readdir);
INO_DIR_IOPS(sysfs_class_iops, sysfs_class_lookup, sysfs_class_readdir);
INO_DIR_IOPS(sysfs_ttyclass_iops, sysfs_ttyclass_lookup, sysfs_ttyclass_readdir);
INO_DIR_IOPS(sysfs_ttyhome_iops, sysfs_ttyhome_lookup, sysfs_ttyhome_readdir);
INO_DIR_IOPS(sysfs_ttydev_iops, sysfs_ttydev_lookup, sysfs_ttydev_readdir);
INO_DIR_IOPS(sysfs_net_iops, sysfs_net_lookup, sysfs_net_readdir);
INO_DIR_IOPS(sysfs_netdev_iops, sysfs_netdev_lookup, sysfs_netdev_readdir);
INO_DIR_IOPS(sysfs_phyclass_iops, sysfs_phyclass_lookup, sysfs_phyclass_readdir);
INO_DIR_IOPS(sysfs_phyhome_iops, sysfs_phyhome_lookup, sysfs_phyhome_readdir);
INO_DIR_IOPS(sysfs_phy_iops, sysfs_phy_lookup, sysfs_phy_readdir);
INO_DIR_IOPS(sysfs_block_iops, sysfs_block_lookup, sysfs_block_readdir);
INO_DIR_IOPS(sysfs_attrdir_iops, sysfs_attrdir_lookup, sysfs_attrdir_readdir);
INO_DIR_IOPS(sysfs_slaves_iops, sysfs_slaves_lookup, sysfs_slaves_readdir);
INO_DIR_IOPS(sysfs_holders_iops, sysfs_holders_lookup, sysfs_holders_readdir);
INO_DIR_IOPS(sysfs_loopdir_iops, sysfs_loopdir_lookup, sysfs_loopdir_readdir);
INO_DIR_IOPS(sysfs_queuedir_iops, sysfs_queuedir_lookup, sysfs_queuedir_readdir);
INO_DIR_IOPS(sysfs_blockdev_iops, sysfs_blockdev_lookup, sysfs_blockdev_readdir);
INO_DIR_IOPS(sysfs_devroot_iops, sysfs_devroot_lookup, sysfs_devroot_readdir);
INO_DIR_IOPS(sysfs_devblock_iops, sysfs_devblock_lookup, sysfs_devblock_readdir);
INO_DIR_IOPS(sysfs_devchar_iops, sysfs_devchar_lookup, sysfs_devchar_readdir);
INO_DIR_IOPS(sysfs_blkpath_iops, sysfs_blkpath_lookup, sysfs_blkpath_readdir);
INO_DIR_IOPS(sysfs_vblock_iops, sysfs_vblock_lookup, sysfs_vblock_readdir);
INO_DIR_IOPS(sysfs_netstat_iops, sysfs_netstat_lookup, sysfs_netstat_readdir);
INO_DIR_IOPS(sysfs_netgrp_iops, sysfs_netgrp_lookup, sysfs_netgrp_readdir);
INO_DIR_IOPS(sysfs_classblock_iops, sysfs_classblock_lookup, sysfs_classblock_readdir);
INO_DIR_IOPS(sysfs_devices_iops, sysfs_devices_lookup, sysfs_devices_readdir);
INO_DIR_IOPS(sysfs_system_iops, sysfs_system_lookup, sysfs_system_readdir);
INO_DIR_IOPS(sysfs_cpu_iops, sysfs_cpu_lookup, sysfs_cpu_readdir);
INO_DIR_IOPS(sysfs_fs_iops, sysfs_fs_lookup, sysfs_fs_readdir);
INO_DIR_IOPS(sysfs_cgroup_iops, sysfs_cgroup_lookup, sysfs_cgroup_readdir);
INO_DIR_IOPS(sysfs_pstore_iops, sysfs_pstore_lookup, sysfs_pstore_readdir);
INO_DIR_IOPS(sysfs_bus_iops, sysfs_bus_lookup, sysfs_bus_readdir);
INO_DIR_IOPS(sysfs_pci_iops, sysfs_pci_lookup, sysfs_pci_readdir);
INO_DIR_IOPS(sysfs_pcidev_iops, sysfs_pcidev_lookup, sysfs_pcidev_readdir);
INO_DIR_IOPS(sysfs_pcidrivers_iops, sysfs_pcidrivers_lookup, sysfs_pcidrivers_readdir);
INO_DIR_IOPS(sysfs_pcidrv_iops, sysfs_pcidrv_lookup, sysfs_pcidrv_readdir);
INO_DIR_IOPS(sysfs_pciroot_iops, sysfs_pciroot_lookup, sysfs_pciroot_readdir);
INO_DIR_IOPS(sysfs_pcidev_entry_iops, sysfs_pcidev_entry_lookup, sysfs_pcidev_entry_readdir);
INO_DIR_IOPS(sysfs_mm_iops, sysfs_mm_lookup, sysfs_mm_readdir);
INO_DIR_IOPS(sysfs_firmware_iops, sysfs_firmware_lookup, sysfs_firmware_readdir);
INO_DIR_IOPS(sysfs_memmap_iops, sysfs_memmap_lookup, sysfs_memmap_readdir);
INO_DIR_IOPS(sysfs_mement_iops, sysfs_mement_lookup, sysfs_mement_readdir);
INO_DIR_IOPS(sysfs_efi_iops, sysfs_efi_lookup, sysfs_efi_readdir);
INO_DIR_IOPS(sysfs_empty_iops, sysfs_empty_lookup, sysfs_empty_readdir);
INO_DIR_IOPS(sysfs_module_iops, sysfs_module_lookup, sysfs_module_readdir);
INO_DIR_IOPS(sysfs_thp_iops, sysfs_thp_lookup, sysfs_thp_readdir);
INO_DIR_IOPS(sysfs_hugepages_iops, sysfs_hugepages_lookup, sysfs_hugepages_readdir);
INO_DIR_IOPS(sysfs_hugepages2m_iops, sysfs_hugepages2m_lookup, sysfs_hugepages2m_readdir);

int sysfs_mount(vfs_mount_t *mnt, void *data)
{
	(void)data;
	vfs_inode_t *root = kmalloc(sizeof(*root));
	if (!root) return -1;
	memset(root, 0, sizeof(*root));
	root->ino      = 1;
	root->mode     = S_IFDIR | 0555;
	root->nlink    = 2;
	root->refcount = 1;
	root->iops     = &sysfs_root_iops;
	root->fops     = &sysfs_dir_fops;
	root->no_cache = 0;   /* top-level names are fixed: see sysfs_mountdir */

	vfs_dentry_t *rd = vfs_dentry_create(NULL, "/", root);
	if (!rd) { kfree(root); return -1; }
	mnt->root = rd;
	return vfs_simple_sb(mnt, NULL);
}

void sysfs_register(void)
{
	vfs_register_fs("sysfs", sysfs_mount);
}
