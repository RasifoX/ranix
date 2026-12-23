/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The root file system from the command line, as Linux's init/do_mounts.c does
 * it when the initramfs has no /init (or there is none):
 *
 *   root=/dev/vda1 | /dev/sda2 | /dev/nvme0n1p2 | UUID=... | PARTUUID=... |
 *        LABEL=... | PARTLABEL=... | MAJ:MIN     the device (Ranix's own names,
 *                                                 /dev/vblk0p0, work as well)
 *   rootfstype=ext4[,vfat...]   the types to try, else the one found on the device
 *   rootflags=noatime,...       mount options (the file system gets its own: subvol=...)
 *   ro (the default) | rw       how / is mounted
 *   rootwait[=SECONDS]          poll until the device appears (USB, slow disks);
 *                               without it the wait is ROOT_WAIT_DEFAULT_S
 *   rootdelay=SECONDS           wait this long first
 *
 * The device's write protection (ranix.disk.rw): root= names the system disk,
 * which is the owner's decision as ranix.disk.rw is, so the root device takes
 * writes whether / is mounted ro or rw (block_root_writable). A file system
 * mounted "ro" is opened writable underneath and marked read-only at the mount,
 * so "mount -o remount,rw /" (what every distribution's boot does after fsck)
 * makes it writable without a second open. Only the root device is lifted; the
 * rest of its disk stays protected. */
#include <kernel/block.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/kprintf.h>
#include <kernel/lib/rootspec.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/net/net.h>
#include <kernel/proc.h>
#include <kernel/rootfs.h>
#include <kernel/vfs.h>
#include <kernel/watchdog.h>
#include <asm/cpu.h>

/* How long root= is waited for when the command line has no rootwait */
#define ROOT_WAIT_DEFAULT_S 15

/* Boot context, before init: the boot CPU waits without sleeping (it is the
 * idle task), running whatever became runnable and keeping the network and
 * the watchdog going, as its idle loop does. */
static void boot_wait_ms(uint64_t ms)
{
	uint64_t end = arch_mono_ns() + ms * 1000000ULL;
	while (arch_mono_ns() < end) {
		watchdog_touch();
		cpu_context_t *c = arch_get_cpu_ctx();
		if (c->need_resched) {
			sched_bsp_wake();
			c->need_resched = 0;
			yield();
		}
		net_poll();
	}
}

static int rd_dev(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
	block_device_t *bd = ctx;
	if (bd->size_blocks && lba + count > bd->size_blocks) return -EIO;
	return block_read(bd, lba, buf, count);
}

/* The file system on bd; 0 and *id filled, else -1 */
static int root_identify(block_device_t *bd, rootspec_fsid_t *id)
{
	uint8_t *buf = kmalloc(2048);
	if (!buf) return -1;
	int r = rootspec_identify(rd_dev, bd, buf, id);
	kfree(buf);
	return r;
}

static int root_matches(block_device_t *bd, const rootspec_t *rs)
{
	char ln[40];
	rootspec_fsid_t id;
	switch (rs->kind) {
	case ROOTSPEC_NAME:
		if (!strcmp(bd->name, rs->value)) return 1;
		if (bd->alias[0] && !strcmp(bd->alias, rs->value)) return 1;   /* root=/dev/sata0p2 of an older entry */
		block_linux_name(bd, ln, sizeof ln);
		return !strcmp(ln, rs->value);
	case ROOTSPEC_DEVNO:
		return bd->devno == ((rs->major << 8) | rs->minor);
	case ROOTSPEC_PARTUUID:
		return bd->part_uuid[0] && rootspec_id_equal(bd->part_uuid, rs->value);
	case ROOTSPEC_PARTLABEL:
		return bd->part_name[0] && !strcmp(bd->part_name, rs->value);
	case ROOTSPEC_UUID:
		return root_identify(bd, &id) == 0 && id.uuid[0] && rootspec_id_equal(id.uuid, rs->value);
	case ROOTSPEC_LABEL:
		return root_identify(bd, &id) == 0 && id.label[0] && !strcmp(id.label, rs->value);
	}
	return 0;
}

static block_device_t *root_find(const rootspec_t *rs)
{
	for (int i = 0; i < block_device_count(); i++) {
		block_device_t *bd = block_device_get(i);
		if (!bd || bd->kernel_only || !bd->size_blocks) continue;
		if (root_matches(bd, rs)) return bd;
	}
	return NULL;
}

/* The same device as a short line for the panic screen, which is cleared
 * and so hid the list above from a photo of it. */
static void root_note_device(block_device_t *bd, const char *ln, const rootspec_fsid_t *id)
{
	char line[160];
	kout_t o;
	kout_init(&o, line, sizeof line);
	kout_s(&o, bd->parent ? "    " : "  ");
	kout_s(&o, ln);
	kout_s(&o, " (");
	kout_s(&o, bd->name);
	kout_s(&o, ") ");
	kout_u(&o, bd->size_blocks >> 11);
	kout_s(&o, " MB");
	if (id) {
		kout_c(&o, ' ');
		kout_s(&o, id->type);
		if (id->label[0]) { kout_s(&o, " LABEL="); kout_s(&o, id->label); }
		if (id->uuid[0]) { kout_s(&o, " UUID="); kout_s(&o, id->uuid); }
	}
	kpanic_note(line);
}

/* Linux's printk_all_partitions, so a wrong root= shows what to write instead.
 * 1 when one of them is a Ventoy stick's own partition. */
static int root_list_devices(void)
{
	int ventoy = 0, noted = 0;
	for (int i = 0; i < block_device_count(); i++) {
		block_device_t *bd = block_device_get(i);
		if (!bd || bd->kernel_only || !bd->size_blocks) continue;
		char ln[40];
		block_linux_name(bd, ln, sizeof ln);
		rootspec_fsid_t id;
		int known = root_identify(bd, &id) == 0;
		kprintf(KERN_ERR "%s%02x%02x %10llu %s (%s)%s%s%s%s%s%s\n", bd->parent ? "  " : "",
		        bd->devno >> 8, bd->devno & 0xff, (unsigned long long)(bd->size_blocks / 2),
		        ln, bd->name, bd->part_uuid[0] ? " PARTUUID=" : "", bd->part_uuid,
		        known ? " " : "", known ? id.type : "",
		        known && id.uuid[0] ? " UUID=" : "", known ? id.uuid : "");
		if (known && (!strcmp(id.label, "VTOYEFI") || !strcmp(id.label, "Ventoy"))) ventoy = 1;
		if (noted++ < 14) root_note_device(bd, ln, known ? &id : NULL);
	}
	if (!noted) kpanic_note("  (no disks found)");
	return ventoy;
}

static void __attribute__((noreturn)) root_fail(const char *spec, block_device_t *bd, int err)
{
	unsigned maj = bd ? bd->devno >> 8 : 0, min = bd ? bd->devno & 0xff : 0;
	const char *given = spec;                     /* as written, for the panic screen */
	if (!strncmp(spec, "/dev/", 5)) spec += 5;   /* as Linux names it here */
	kprintf(KERN_ERR "VFS: Cannot open root device \"%s\" or unknown-block(%u,%u): error %d\n",
	        spec, maj, min, err);
	kprintf(KERN_ERR "Please append a correct \"root=\" boot option; here are the available partitions:\n");
	char line[160];
	kout_t o;
	kout_init(&o, line, sizeof line);
	kout_s(&o, "root    root=");
	kout_s(&o, given);
	kout_s(&o, bd ? " found, but no file system mounted from it" : " not found; the disks seen:");
	kpanic_note(line);
	int ventoy = root_list_devices();
	/* Ventoy hands its own loader the image as a file on its exFAT partition;
	 * only a Linux initramfs that knows Ventoy finds the file system inside */
	if (ventoy) {
		kpanic_note("hint    this is a Ventoy stick: the image's root is a file inside it.");
		kpanic_note("        Write the image to a stick directly (dd, Rufus DD mode).");
	} else if (!bd) {
		kpanic_note("hint    rootwait waits for a slow disk; root=/dev/sdXN or LABEL= pick another");
	}
	static char msg[96];
	const char *pre = "VFS: Unable to mount root fs on unknown-block(";
	size_t n = strlen(pre);
	memcpy(msg, pre, n);
	char num[24];
	int k = 0;
	unsigned v[2] = { maj, min };
	for (int j = 0; j < 2; j++) {
		char t[12];
		int ti = 0;
		do { t[ti++] = (char)('0' + v[j] % 10); v[j] /= 10; } while (v[j]);
		while (ti) num[k++] = t[--ti];
		num[k++] = j ? ')' : ',';
	}
	memcpy(msg + n, num, (size_t)k);
	msg[n + k] = '\0';
	kpanic(msg);
}

/* ro unless rw, the later of the two winning as on Linux */
static int root_readonly(void)
{
	const char *s = cmdline_str();
	int ro = 1;
	for (const char *p = s; p && *p; ) {
		while (*p == ' ') p++;
		const char *e = p;
		while (*e && *e != ' ') e++;
		if (e - p == 2 && p[0] == 'r' && (p[1] == 'o' || p[1] == 'w')) ro = p[1] == 'o';
		p = e;
	}
	return ro;
}

/* rootflags=: the generic options as mount(8) maps them, and the file system's own
 * (subvol=root, errors=remount-ro), comma separated, in own (cap bytes) for it. */
static unsigned long root_flags(unsigned long fl, char *own, size_t cap)
{
	static const struct { const char *o; unsigned long set, clr; } opts[] = {
		{ "ro", MS_RDONLY, 0 }, { "rw", 0, MS_RDONLY }, { "nosuid", MS_NOSUID, 0 },
		{ "nodev", MS_NODEV, 0 }, { "noexec", MS_NOEXEC, 0 }, { "noatime", MS_NOATIME, 0 },
		{ "nodiratime", MS_NODIRATIME, 0 }, { "relatime", 0, MS_NOATIME | MS_STRICTATIME },
		{ "strictatime", MS_STRICTATIME, MS_NOATIME }, { "defaults", 0, 0 },
	};
	char buf[256];
	size_t n = 0;
	own[0] = '\0';
	if (!cmdline_get("rootflags", buf, sizeof buf)) return fl;
	for (char *p = buf; *p; ) {
		char *e = p;
		while (*e && *e != ',') e++;
		char c = *e;
		*e = '\0';
		size_t i;
		for (i = 0; i < sizeof opts / sizeof opts[0]; i++)
			if (!strcmp(p, opts[i].o)) { fl = (fl | opts[i].set) & ~opts[i].clr; break; }
		size_t len = (size_t)(e - p);
		if (i == sizeof opts / sizeof opts[0] && len && n + len + 2 <= cap) {
			if (n) own[n++] = ',';
			memcpy(own + n, p, len + 1);
			n += len;
		}
		p = c ? e + 1 : e;
	}
	return fl;
}

/* Mount bd as / with one of the types in list (comma separated), or the type
 * found on it. 0, and *type the one that worked. */
static int root_try_types(block_device_t *bd, const char *list, unsigned long fl, const char *own, const char **type)
{
	static char t[64];
	if (list) {
		size_t n = strlen(list);
		if (n >= sizeof t) n = sizeof t - 1;
		memcpy(t, list, n);
		t[n] = '\0';
	} else {
		rootspec_fsid_t id;
		if (root_identify(bd, &id) != 0) return -EINVAL;
		memcpy(t, id.type, sizeof id.type);
	}
	char src[40] = "/dev/";
	memcpy(src + 5, bd->name, strlen(bd->name) + 1);
	for (char *p = t; *p; ) {
		char *e = p;
		while (*e && *e != ',') e++;
		char c = *e;
		*e = '\0';
		/* writable underneath, read-only at the mount: see the top of this file.
		 * One that is only ever read (iso9660) says EACCES to that. */
		const char *o = own[0] ? own : NULL;
		int r = vfs_fstype_props(p) & FS_ON_DISK ? vfs_mount_root(p, bd, fl & ~MS_RDONLY, src, o) : -ENODEV;
		if (r == -EACCES) r = vfs_mount_root(p, bd, fl | MS_RDONLY, src, o);
		if (r == 0) {
			if (fl & MS_RDONLY) vfs_remount("/", fl, NULL);
			*type = p;
			return 0;
		}
		p = c ? e + 1 : e;
	}
	return -EINVAL;
}

static void root_mount_dev(void)
{
	/* devtmpfs on the new root's /dev, as Linux with CONFIG_DEVTMPFS_MOUNT; the
	 * rest (proc, sys, run) is init's to mount */
	vfs_stat_t st;
	if (vfs_stat("/dev", &st) == 0 && S_ISDIR(st.mode) && vfs_mount("/dev", "devtmpfs", NULL) == 0)
		kprintf(KERN_INFO "devtmpfs: mounted\n");
	else
		kprintf(KERN_ERR "devtmpfs: error mounting %d\n", -ENOENT);
	if (vfs_stat("/dev/console", &st) != 0)
		kprintf(KERN_WARN "Warning: unable to open an initial console.\n");
}

int rootfs_wanted(void)
{
	char spec[8];
	return cmdline_get("root", spec, sizeof spec) != NULL;
}

/* Wait for root=, mount it on /, put devtmpfs on its /dev. A stop with the list
 * of devices when it cannot, never a hang (unless rootwait asks to wait). */
void rootfs_mount(void)
{
	char spec[128], arg[16];
	if (!cmdline_get("root", spec, sizeof spec) || !spec[0]) root_fail("", NULL, -EINVAL);
	rootspec_t rs;
	int bad = rootspec_parse(spec, &rs) != 0;

	if (cmdline_get("rootdelay", arg, sizeof arg)) {
		unsigned s = 0;
		for (char *p = arg; *p >= '0' && *p <= '9'; p++) s = s * 10 + (unsigned)(*p - '0');
		kprintf(KERN_INFO "Waiting %u sec before mounting root device...\n", s);
		boot_wait_ms((uint64_t)s * 1000);
	}
	block_device_t *bd = bad ? NULL : root_find(&rs);
	if (!bd && !bad) {
		/* rootwait waits for ever, rootwait=N for N seconds (Linux 6.5). Without
		 * it the device still gets ROOT_WAIT_DEFAULT_S: a USB stick shows up only
		 * once its controller has enumerated it and the stick says it is ready,
		 * which can be seconds after this point; an image whose boot entry has no
		 * rootwait stopped here on such a stick. Linux stops at once there. */
		uint64_t limit = ROOT_WAIT_DEFAULT_S;
		int asked = cmdline_get("rootwait", arg, sizeof arg) != NULL;
		if (asked) {
			limit = 0;
			for (char *p = arg; *p >= '0' && *p <= '9'; p++) limit = limit * 10 + (uint64_t)(*p - '0');
		}
		uint64_t t0 = arch_mono_ns();
		uint64_t end = limit ? t0 + limit * 1000000000ULL : 0;
		if (asked)
			kprintf(KERN_INFO "Waiting for root device %s...\n", spec);
		else
			kprintf(KERN_INFO "Waiting up to %u s for root device %s (rootwait waits for ever)...\n",
			        (unsigned)limit, spec);
		while (!(bd = root_find(&rs)) && (!end || arch_mono_ns() < end))
			boot_wait_ms(5);
		if (bd)
			kprintf(KERN_INFO "root device %s appeared after %llu ms\n", bd->name,
			        (unsigned long long)((arch_mono_ns() - t0) / 1000000));
	}
	if (!bd) root_fail(spec, NULL, -ENXIO);

	block_root_writable(bd);
	char types[64];
	const char *list = cmdline_get("rootfstype", types, sizeof types) ? types : NULL;
	char own[256];
	unsigned long fl = mnt_flags_of(root_flags(root_readonly() ? MS_RDONLY : 0, own, sizeof own));
	const char *type = NULL;
	int r = root_try_types(bd, list, fl, own, &type);
	if (r) {
		kprintf(KERN_ERR "List of all bdev filesystems:\n");
		const char *name;
		for (int i = 0; (name = vfs_fstype_name(i)) != NULL; i++)
			if (vfs_fstype_props(name) & FS_ON_DISK) kprintf(KERN_ERR " %s\n", name);
		root_fail(spec, bd, r);
	}
	kprintf(KERN_INFO "VFS: Mounted root (%s filesystem)%s on device %u:%u.\n", type,
	        (vfs_path_mnt_flags("/") & MS_RDONLY) ? " readonly" : "", bd->devno >> 8, bd->devno & 0xff);
	root_mount_dev();
}
