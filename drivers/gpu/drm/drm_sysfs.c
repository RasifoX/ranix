/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The /sys entries libdrm, Mesa's loader, udev and Xorg read to find a DRM device
 * and its bus. As on Linux the device nodes live below the device that drives
 * them, and the other names are links there:
 *
 *   /sys/devices/pci0000:00/0000:00:02.0/drm/card0/{dev,uevent,subsystem@,device@,card0-<conn>-1/}
 *   /sys/devices/pci0000:00/0000:00:02.0/drm/renderD128/{dev,uevent,subsystem@,device@}
 *       (the display's PCI function, from kernel/fs/sysfs.c's PCI tree; a
 *       display on no PCI bus is /sys/devices/platform/simple-framebuffer.0)
 *   /sys/class/drm/{card0,renderD128,card0-<conn>-1}@  /sys/dev/char/226:{0,128}@
 *       (and the input nodes' 13:M links, from drivers/input/input_sysfs.c)
 *   /sys/class/drm/version
 *
 * libdrm's drmGetDevices2: stat(".../device/drm") says "this is DRM", readlink of
 * ".../device/subsystem" names the bus, PCI_SLOT_NAME in ".../device/uevent" the
 * address. udev walks card0's parents up the directories above it, which is how
 * Xorg ties card0 to its PCI function and opens the card once. The tree is
 * generated on lookup, like the rest of sysfs.
 */
#include <kernel/ino.h>
#include <kernel/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/hal.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/uevent.h>
#include <kernel/device.h>
#include "drm_priv.h"
#include "i915/ranix_gt.h"


enum {
	N_NONE, N_DEVCHAR, N_CLASS, N_NODE0, N_NODE1, N_PLAT, N_PCIDRM, N_CONN, N_PLATROOT,
	F_FIRST,
	F_DEV0 = F_FIRST, F_DEV1, F_UEV0, F_UEV1, F_UEVC, F_VERSION, F_PUEVENT,
	F_CSTATUS, F_CENABLED, F_CDPMS, F_CMODES, F_FLIP, F_GT, F_POWER, F_ACPI,
	L_FIRST,
	L_SUBDRM = L_FIRST, L_SUBPLAT, L_DRIVER, L_DEVICE, L_CARD0, L_RENDER, L_CONNL,
};

typedef struct { const char *name; int node; } child_t;

/* the render node is the last of its list, and left out where the card does not draw */
static const child_t ch_devchar[] = { { "226:0", L_CARD0 }, { "226:128", L_RENDER } };
static const child_t ch_class[]   = { { "card0", L_CARD0 }, { "card0-X-1", L_CONNL },
                                      { "version", F_VERSION }, { "ranix_flip", F_FLIP },
                                      { "ranix_gt", F_GT }, { "ranix_power", F_POWER },
                                      { "ranix_acpi_tables", F_ACPI }, { "renderD128", L_RENDER } };
static const child_t ch_node0[]   = { { "dev", F_DEV0 }, { "uevent", F_UEV0 }, { "subsystem", L_SUBDRM },
                                      { "device", L_DEVICE }, { "card0-X-1", N_CONN } };
static const child_t ch_node1[]   = { { "dev", F_DEV1 }, { "uevent", F_UEV1 }, { "subsystem", L_SUBDRM }, { "device", L_DEVICE } };
static const child_t ch_plat[]    = { { "uevent", F_PUEVENT }, { "subsystem", L_SUBPLAT }, { "driver", L_DRIVER }, { "drm", N_PCIDRM } };
static const child_t ch_pcidrm[]  = { { "card0", N_NODE0 }, { "renderD128", N_NODE1 } };
static const child_t ch_conn[]    = { { "status", F_CSTATUS }, { "enabled", F_CENABLED }, { "dpms", F_CDPMS },
                                      { "modes", F_CMODES }, { "uevent", F_UEVC }, { "subsystem", L_SUBDRM }, { "device", L_DEVICE } };
static const child_t ch_platroot[] = { { "simple-framebuffer.0", N_PLAT } };

/* Closed by default: what libdrm and Mesa need to find the device is world-readable,
 * as on Linux; Ranix's own control and diagnostic files are root's alone, and only
 * ranix_flip, ranix_gt and the uevent files take writes. */
static uint32_t node_mode(int node)
{
	if (node < F_FIRST) return S_IFDIR | 0555;
	if (node >= L_FIRST) return S_IFLNK | 0777;
	switch (node) {
	case F_FLIP: case F_GT:     return S_IFREG | 0600;
	case F_POWER: case F_ACPI:  return S_IFREG | 0400;
	case F_UEV0: case F_UEV1: case F_UEVC: return S_IFREG | 0644;   /* a write sends the event again */
	default:                    return S_IFREG | 0444;
	}
}

static const child_t *children(int node, int *n)
{
#define R(a) do { *n = (int)(sizeof(a) / sizeof(a[0])) - !drm_renders(); return a; } while (0)
#define C(a) do { *n = (int)(sizeof(a) / sizeof(a[0])); return a; } while (0)
	int ready = drm_is_ready();
	switch (node) {
	case N_DEVCHAR: if (!ready) break; R(ch_devchar);
	case N_CLASS:   if (!ready) { *n = 1; return &ch_class[2]; } R(ch_class);
	case N_NODE0:   C(ch_node0);
	case N_NODE1:   C(ch_node1);
	case N_PLAT:    C(ch_plat);
	case N_PCIDRM:  R(ch_pcidrm);
	case N_CONN:    C(ch_conn);
	case N_PLATROOT: C(ch_platroot);
	}
#undef C
#undef R
	*n = 0;
	return NULL;
}

static const char *conn_name(void)
{
	return drm_display() && drm_display()->conn_type == DRM_MODE_CONNECTOR_eDP ? "card0-eDP-1" : "card0-Virtual-1";
}

static const char *child_name(const child_t *c)
{
	return c->node == N_CONN || c->node == L_CONNL ? conn_name() : c->name;
}

/* Where a directory of this tree is, from /sys: below the display's PCI
 * function, or below its platform device when it has none. Length, or -1. */
static int home(int node, char *o, int cap)
{
	int n;
	if (node == N_DEVCHAR) { strcpy(o, "/dev/char"); return 9; }
	if (node == N_CLASS)   { strcpy(o, "/class/drm"); return 10; }
	if (drm_pci_found) n = sysfs_pci_devpath(drm_sysfs_pci_bdf(), o, cap - 48);
	else { strcpy(o, "/devices/platform/simple-framebuffer.0"); n = 38; }
	if (n < 0 || cap < n + 48) return -1;
	if (node == N_PLATROOT) { n -= 21; o[n] = '\0'; return n; }
	if (node == N_PLAT) return n;
	strcpy(o + n, "/drm"); n += 4;
	if (node == N_PCIDRM) return n;
	strcpy(o + n, node == N_NODE1 ? "/renderD128" : "/card0"); n += node == N_NODE1 ? 11 : 6;
	if (node == N_CONN) { o[n++] = '/'; strcpy(o + n, conn_name()); n += (int)strlen(conn_name()); }
	return n;
}

/* the link named by node in directory dir, as Linux's relative link */
static vfs_inode_t *mk_link(int dir, int node)
{
	char from[256], to[256];
	if (home(dir, from, sizeof from) < 0) return NULL;
	switch (node) {
	case L_SUBDRM:  strcpy(to, "/class/drm"); break;
	case L_SUBPLAT: strcpy(to, "/bus/platform"); break;
	case L_DRIVER:
		strcpy(to, "/bus/");
		strcpy(to + 5, drm_display() ? drm_display()->sysfs_driver : "platform/drivers/simple-framebuffer");
		break;
	case L_DEVICE:  /* a node's device is the PCI or platform device; a connector's, its card */
		if (home(dir == N_CONN ? N_NODE0 : N_PLAT, to, sizeof to) < 0) return NULL;
		break;
	default:
		if (home(node == L_CARD0 ? N_NODE0 : node == L_RENDER ? N_NODE1 : N_CONN, to, sizeof to) < 0) return NULL;
		break;
	}
	return sysfs_link(from, to);
}

static vfs_iops_t dir_iops;
static vfs_fops_t file_fops, dir_fops;

static vfs_inode_t *mk(int node)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->refcount = 1;
	in->priv = (void *)(uintptr_t)node;
	in->priv_static = 1;
	if (node < F_FIRST) {
		in->mode = S_IFDIR | 0555; in->nlink = 2; in->iops = &dir_iops; in->fops = &dir_fops; in->no_cache = 1;
	} else {
		in->mode = node_mode(node); in->nlink = 1; in->fops = &file_fops; in->size = 4096;
	}
	return in;
}

static vfs_inode_t *dir_lookup(vfs_inode_t *dir, const char *name)
{
	int n, d = (int)(uintptr_t)dir->priv;
	const child_t *c = children(d, &n);
	for (int i = 0; i < n; i++)
		if (strcmp(child_name(&c[i]), name) == 0) return c[i].node >= L_FIRST ? mk_link(d, c[i].node) : mk(c[i].node);
	if (d == N_DEVCHAR) {                  /* 13:M, then what kernel/device.c's devices added */
		vfs_inode_t *in = input_sysfs_devchar_lookup(name);
		return in ? in : sysfs_dev_lookup("/dev/char", name);
	}
	return NULL;
}

static int dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	int n;
	const child_t *c = children((int)(uintptr_t)dir->priv, &n);
	if ((int)idx >= n && (int)(uintptr_t)dir->priv == N_DEVCHAR) {   /* then the input nodes */
		uint32_t at = idx - (uint32_t)n, ni = 0;
		if (input_sysfs_devchar_readdir(at, out) != 0) {
			while (input_sysfs_devchar_readdir(ni, out) == 0) ni++;
			if (sysfs_dev_readdir("/dev/char", at - ni, out) != 0) return -1;
		}
		out->next_off = idx + 1;
		return 0;
	}
	if ((int)idx >= n) return -1;
	const char *nm = child_name(&c[idx]);
	int node = c[idx].node;
	out->ino = 0;
	out->mode = node_mode(node);
	out->next_off = idx + 1;
	size_t l = strlen(nm);
	memcpy(out->name, nm, l + 1);
	return 0;
}

/* ── file contents ── */

static int puts_(char *o, const char *s) { size_t l = strlen(s); memcpy(o, s, l); return (int)l; }

static int putdec(char *o, uint32_t v)
{
	char t[12]; int n = 0, i = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) o[i++] = t[--n];
	return i;
}

static int gen(int node, char *o)
{
	int n = 0;
	switch (node) {
	case F_DEV0: case F_DEV1:
		n += puts_(o + n, "226:");
		n += putdec(o + n, node == F_DEV0 ? 0 : DRM_MINOR_RENDER);
		o[n++] = '\n';
		break;
	case F_UEV0: case F_UEV1:
		n += puts_(o + n, "MAJOR=226\nMINOR=");
		n += putdec(o + n, node == F_UEV0 ? 0 : DRM_MINOR_RENDER);
		n += puts_(o + n, node == F_UEV0 ? "\nDEVNAME=dri/card0\n" : "\nDEVNAME=dri/renderD128\n");
		n += puts_(o + n, "DEVTYPE=drm_minor\n");
		break;
	case F_UEVC:    n += puts_(o + n, "DEVTYPE=drm_connector\n"); break;
	case F_VERSION: n += puts_(o, "drm 1.1.0 20060810\n"); break;
	case F_PUEVENT:   /* the platform device a display on no PCI bus stands on */
		n += puts_(o + n, "DRIVER=");
		n += puts_(o + n, drm_driver_name);
		n += puts_(o + n, "\nMODALIAS=platform:simple-framebuffer\n");
		break;
	case F_CSTATUS:  n += puts_(o, drm_kms_connector_status() ? "connected\n" : "disconnected\n"); break;
	case F_CENABLED: n += puts_(o, "enabled\n"); break;
	case F_GT:
		n += ranix_gt_status(o);
		break;
	case F_POWER:
		n += ranix_power_status(o);
		break;
	case F_FLIP:
		o[n++] = (char)('0' + drm_kms_hwflip(-1));
		o[n++] = '\n';
		n += drm_kms_debug(o + n);
		break;
	case F_CDPMS: {
		static const char *const d[] = { "On\n", "Standby\n", "Suspend\n", "Off\n" };
		uint32_t v = drm_kms_dpms();
		n += puts_(o, d[v < 4 ? v : 0]);
		break;
	}
	case F_CMODES: {                       /* every size the connector offers, preferred first */
		uint32_t wh[32];
		int k = drm_kms_modes(wh, 16);
		for (int i = 0; i < k; i++) {
			n += putdec(o + n, wh[2 * i]); o[n++] = 'x'; n += putdec(o + n, wh[2 * i + 1]); o[n++] = '\n';
		}
		break;
	}
	}
	return n;
}

/* ranix_acpi_tables (root, read only): every table the XSDT/RSDT lists except the
 * MSDM/SLIC licence tables, then the
 * DSDT, raw and back to back (each starts with its own header and length), for
 * offline decoding with ACPICA's tools. Diagnostic only; nothing is evaluated. */
#ifdef __x86_64__
#include <asm/mmu.h>
uint64_t mb2_get_rsdp(void);
static int acpi_table_list(uint64_t *pa, uint32_t *ln, int max)
{
	uint64_t r = mb2_get_rsdp();
	if (!r) return 0;
	const uint8_t *rs = (const uint8_t *)PHYS_TO_VIRT(r);
	if (memcmp(rs, "RSD PTR ", 8)) return 0;
	uint64_t root; int w;
	if (rs[15] >= 2 && *(const uint64_t *)(rs + 24)) { root = *(const uint64_t *)(rs + 24); w = 8; }
	else { root = *(const uint32_t *)(rs + 16); w = 4; }
	const uint8_t *rt = (const uint8_t *)PHYS_TO_VIRT(root);
	uint32_t rl = *(const uint32_t *)(rt + 4);
	if (rl < 36 || rl > 4096) return 0;
	int n = 0;
	for (uint32_t off = 36; off + (uint32_t)w <= rl && n < max - 1; off += (uint32_t)w) {
		uint64_t t = 0;
		memcpy(&t, rt + off, (size_t)w);
		if (!t) continue;
		const uint8_t *h = (const uint8_t *)PHYS_TO_VIRT(t);
		uint32_t l = *(const uint32_t *)(h + 4);
		if (l < 36 || l > (4u << 20)) continue;
		if (!memcmp(h, "MSDM", 4) || !memcmp(h, "SLIC", 4)) continue;   /* Windows licence data: not ours to hand out */
		pa[n] = t; ln[n] = l; n++;
		if (!memcmp(h, "FACP", 4) && l >= 44 && n < max) {      /* the DSDT hangs off the FADT */
			uint64_t d = *(const uint32_t *)(h + 40);
			if (l >= 148 && *(const uint64_t *)(h + 140)) d = *(const uint64_t *)(h + 140);
			const uint8_t *dh = d ? (const uint8_t *)PHYS_TO_VIRT(d) : 0;
			if (dh && !memcmp(dh, "DSDT", 4)) {
				uint32_t dl = *(const uint32_t *)(dh + 4);
				if (dl >= 36 && dl <= (4u << 20)) { pa[n] = d; ln[n] = dl; n++; }
			}
		}
	}
	return n;
}
static ssize_t acpi_read(vfs_file_t *f, void *buf, size_t len)
{
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM_;
	uint64_t pa[64]; uint32_t ln[64];
	int n = acpi_table_list(pa, ln, 64);
	uint64_t pos = (uint64_t)f->pos, base = 0;
	for (int i = 0; i < n; i++) {
		if (pos < base + ln[i]) {
			size_t c = (size_t)(base + ln[i] - pos);
			if (c > len) c = len;
			if (fop_copy_to(buf, (const void *)(PHYS_TO_VIRT(pa[i]) + (pos - base)), c) != 0) return -EFAULT_;
			f->pos += (off_t)c;
			return (ssize_t)c;
		}
		base += ln[i];
	}
	return 0;
}
#endif

static ssize_t file_read(vfs_file_t *f, void *buf, size_t len)
{
	if (!(node_mode((int)(uintptr_t)f->inode->priv) & 0004) && !capable_task(task_current(), CAP_DAC_OVERRIDE)) return -EACCES_;
#ifdef __x86_64__
	if ((int)(uintptr_t)f->inode->priv == F_ACPI) return acpi_read(f, buf, len);
#endif
	char tmp[1600];
	int n = gen((int)(uintptr_t)f->inode->priv, tmp);
	if (f->pos >= n) return 0;
	size_t c = (size_t)(n - f->pos);
	if (c > len) c = len;
	if (fop_copy_to(buf, tmp + f->pos, c) != 0) return -EFAULT_;
	f->pos += (off_t)c;
	return (ssize_t)c;
}

/* ranix_flip: "1" puts client buffers on the plane directly, "0" copies them; "2" is
 * "1" where KMS waits for the picture even if the device keeps the order itself; "t" and
 * "l" are the display's and KMS's own checks */
static ssize_t file_write(vfs_file_t *f, const void *buf, size_t len)
{
	int node = (int)(uintptr_t)f->inode->priv;
	if (node == F_UEV0 || node == F_UEV1 || node == F_UEVC) {   /* udevadm trigger: the device's event again */
		char text[512], env[128];
		if (len >= sizeof(text)) return -EINVAL_;
		if (fop_copy_from(text, buf, len) != 0) return -EFAULT_;
		int n = gen(node, env);
		char path[256];
		if (home(node == F_UEV0 ? N_NODE0 : node == F_UEV1 ? N_NODE1 : N_CONN, path, sizeof path) < 0) return -ENODEV_;
		return uevent_synth(text, len, path, "drm", env, (size_t)n);
	}
	if (node != F_FLIP && node != F_GT) return -EACCES_;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM_;
	if (node == F_GT) {
		char cmd[16];
		size_t n = len < sizeof(cmd) ? len : sizeof(cmd);
		if (fop_copy_from(cmd, buf, n) != 0) return -EFAULT_;
		if (mutex_lock_killable(&drm_lock)) return -EINTR_;
		int r = ranix_gt_command(cmd, n);
		mutex_unlock(&drm_lock);
		return r < 0 ? r : (ssize_t)len;
	}
	char c;
	if (!len || fop_copy_from(&c, buf, 1) != 0) return -EFAULT_;
	if ((c < '0' || c > '2') && c != 't' && c != 'l') return -EINVAL_;
	if (mutex_lock_killable(&drm_lock)) return -EINTR_;
	int r = c == 't' ? drm_kms_selftest() : c == 'l' ? drm_kms_layouts_selftest() : drm_kms_hwflip(c - '0');
	mutex_unlock(&drm_lock);
	return r < 0 ? r : (ssize_t)len;
}

INO_DIR_IOPS(dir_iops, dir_lookup, dir_readdir);
static vfs_fops_t file_fops = { .read = file_read, .write = file_write };
static vfs_fops_t dir_fops  = { 0 };

/* The function the display is on, as bus << 8 | dev << 3 | fn, once its
 * driver is up (Linux makes the drm directory when the driver binds); else -1 */
int drm_sysfs_pci_bdf(void)
{
	return drm_pci_found && drm_is_ready() ? (drm_pci_bus << 8) | (drm_pci_dev << 3) | drm_pci_fn : -1;
}

/* the directories sysfs.c hands out: /sys/dev/char, /sys/class/drm, the drm
 * directory in the display's PCI function, and /sys/devices/platform when
 * the display is on no PCI bus */
int drm_sysfs_platform(void) { return !drm_pci_found && drm_is_ready(); }

vfs_inode_t *drm_sysfs_root(const char *which)
{
	if (strcmp(which, "devices/platform") == 0) return drm_sysfs_platform() ? mk(N_PLATROOT) : NULL;
	return mk(strcmp(which, "dev/char") == 0 ? N_DEVCHAR : strcmp(which, "pci/drm") == 0 ? N_PCIDRM : N_CLASS);
}
