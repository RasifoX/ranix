/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The sysfs device tree as Linux lays it out. On Linux every device is a
 * directory below /sys/devices, nested under the device it hangs off: PCI
 * functions under /sys/devices/pci0000:00 (and under their bridge), the DRM
 * card under its PCI function (.../0000:00:02.0/drm/card0). The other names
 * are relative links into that tree: /sys/bus/pci/devices/ADDR,
 * /sys/class/drm/card0, /sys/dev/char/226:0, and a device's "device" and
 * "subsystem" links. udev finds a device's parents by walking up the
 * directories above it: that is how Xorg ties card0 to its PCI function (and
 * opens it once), and how ID_PATH and /dev/disk/by-path are made. When
 * /sys/dev/char/226:0 was a directory of its own, udev saw card0 with no
 * parent and DEVPATH=/dev/char/226:0.
 *
 * Checks: each /sys/bus/pci/devices entry is a link to a directory below
 * /sys/devices/pci0000:BB whose parent is the root bus or a bridge, with
 * subsystem -> .../bus/pci and PCI_SLOT_NAME its own name; card0 (when there
 * is one) is a link into /sys/devices, its device link names a PCI function
 * whose subsystem is pci, its directory is DEVICE/drm/card0, walking up from it
 * finds the same function, and /sys/dev/char/226:0 resolves to the same place.
 * Block and net devices the same way: /sys/class/{block,net}/NAME, /sys/block/
 * NAME and /sys/dev/block/MAJ:MIN lead into /sys/devices, with subsystem and a
 * device link to the directory above (sda's is its SCSI device, eth0's its
 * PCI function). The same on Linux 5.15 (a VM with 43 functions, bridges, a
 * card0, a SCSI disk and loop devices).
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

/* A path with every link followed and "." and ".." applied, by hand (the C
 * library's realpath may ask /proc for the answer instead of walking). */
static int resolve(const char *in, char *out, size_t cap)
{
	char work[8200], cur[4096] = "";
	snprintf(work, sizeof work, "%s", in);
	for (int links = 0; links < 40; ) {
		char *p = work, next[8200];
		size_t cl = strlen(cur);
		int followed = 0;
		while (*p) {
			while (*p == '/') p++;
			if (!*p) break;
			char *e = strchr(p, '/');
			size_t l = e ? (size_t)(e - p) : strlen(p);
			if (l == 1 && p[0] == '.') { p += l; continue; }
			if (l == 2 && p[0] == '.' && p[1] == '.') {
				char *s = strrchr(cur, '/');
				if (s) *s = 0;
				cl = strlen(cur);
				p += l;
				continue;
			}
			if (cl + 1 + l >= sizeof cur) return -1;
			cur[cl++] = '/'; memcpy(cur + cl, p, l); cur[cl += l] = 0;
			p += l;
			char t[4096];
			ssize_t n = readlink(cur, t, sizeof t - 1);
			if (n < 0) { if (errno == EINVAL) continue; return -1; }
			t[n] = 0;
			char *s = strrchr(cur, '/');
			*s = 0;
			if (t[0] == '/') cur[0] = 0;
			snprintf(next, sizeof next, "%s/%s", t, p);
			snprintf(work, sizeof work, "%s", next);
			followed = 1;
			links++;
			break;
		}
		if (!followed) {
			snprintf(out, cap, "%s", cur[0] ? cur : "/");
			return 0;
		}
	}
	return -1;
}

static int rdfile(const char *path, char *buf, int len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	int n = (int)read(fd, buf, (size_t)len - 1);
	close(fd);
	if (n >= 0) buf[n] = 0;
	return n;
}

/* the last name of where link points, "" when it is no link */
static const char *link_base(const char *link, char *buf, size_t cap)
{
	ssize_t n = readlink(link, buf, cap - 1);
	if (n < 0) { buf[0] = 0; return buf; }
	buf[n] = 0;
	char *s = strrchr(buf, '/');
	return s ? s + 1 : buf;
}

static int is_link(const char *p)
{
	struct stat st;
	return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
}

/* PCI_SLOT_NAME from a function directory's uevent */
static int slot_name(const char *dir, char *out, size_t cap)
{
	char p[4200], u[1024];
	snprintf(p, sizeof p, "%s/uevent", dir);
	if (rdfile(p, u, sizeof u) <= 0) return -1;
	char *s = strstr(u, "PCI_SLOT_NAME=");
	if (!s) return -1;
	s += 14;
	size_t l = strcspn(s, "\n");
	if (l >= cap) return -1;
	memcpy(out, s, l); out[l] = 0;
	return 0;
}

static int pci_checked;

static void one_pci(const char *name)
{
	char link[512], real[4096], b[512], s[64];
	snprintf(link, sizeof link, "/sys/bus/pci/devices/%s", name);
	if (!is_link(link)) { FAIL("%s is no link into /sys/devices", link); return; }
	if (resolve(link, real, sizeof real) != 0) { FAIL("%s does not resolve", link); return; }
	if (strncmp(real, "/sys/devices/pci0000:", 21) != 0) { FAIL("%s -> %s, not below /sys/devices/pci0000:BB", link, real); return; }
	const char *base = strrchr(real, '/') + 1;
	if (strcmp(base, name)) FAIL("%s -> %s: another name", link, real);
	char sub[4200];
	snprintf(sub, sizeof sub, "%s/subsystem", real);
	if (strcmp(link_base(sub, b, sizeof b), "pci")) FAIL("%s/subsystem -> '%s', want .../bus/pci", real, b);
	if (slot_name(real, s, sizeof s) != 0 || strcmp(s, name)) FAIL("%s/uevent PCI_SLOT_NAME '%s'", real, s);
	/* its parent is the root bus or a bridge (class 0x0604xx or 0x0607xx) */
	char parent[4096];
	snprintf(parent, sizeof parent, "%s", real);
	*strrchr(parent, '/') = 0;
	const char *pb = strrchr(parent, '/') + 1;
	if (strncmp(pb, "pci0000:", 8) != 0) {
		char cp[4200], c[64];
		snprintf(cp, sizeof cp, "%s/class", parent);
		unsigned long cls = rdfile(cp, c, sizeof c) > 0 ? strtoul(c, NULL, 16) : 0;
		if ((cls >> 8) != 0x0604 && (cls >> 8) != 0x0607) FAIL("%s sits in %s, no bridge (class %06lx)", name, parent, cls);
	}
	pci_checked++;
}

/* udev's parent walk: up from a device's directory to the first whose
 * subsystem is pci */
static int pci_parent_of(const char *dir, char *out, size_t cap)
{
	char cur[4096], sub[4200], b[512];
	snprintf(cur, sizeof cur, "%s", dir);
	while (strlen(cur) > strlen("/sys/devices")) {
		char *s = strrchr(cur, '/');
		*s = 0;
		snprintf(sub, sizeof sub, "%s/subsystem", cur);
		if (strcmp(link_base(sub, b, sizeof b), "pci") == 0) { snprintf(out, cap, "%s", cur); return 0; }
	}
	return -1;
}

static void check_drm(void)
{
	char card[4096], dev[4096], b[512], s[64], want[4200], viadev[4096], up[4096], p[4200];
	struct stat st;
	if (lstat("/sys/class/drm/card0", &st) != 0) { printf("no card0: the PCI tree only\n"); return; }
	if (!S_ISLNK(st.st_mode)) FAIL("/sys/class/drm/card0 is no link into /sys/devices");
	if (resolve("/sys/class/drm/card0", card, sizeof card) != 0) { FAIL("card0 does not resolve"); return; }
	if (strncmp(card, "/sys/devices/", 13)) FAIL("card0 -> %s, not below /sys/devices", card);
	if (strcmp(link_base("/sys/class/drm/card0/subsystem", b, sizeof b), "drm")) FAIL("card0/subsystem -> '%s'", b);
	if (!is_link("/sys/class/drm/card0/device")) { FAIL("card0/device is no link"); return; }
	if (resolve("/sys/class/drm/card0/device", dev, sizeof dev) != 0) { FAIL("card0/device does not resolve"); return; }
	snprintf(want, sizeof want, "%s/drm/card0", dev);
	if (strcmp(card, want)) FAIL("card0 is %s, not below its device %s", card, dev);
	snprintf(p, sizeof p, "%s/subsystem", dev);
	if (strcmp(link_base(p, b, sizeof b), "pci") == 0) {
		const char *dn = link_base("/sys/class/drm/card0/device", b, sizeof b);
		char devname[64];
		snprintf(devname, sizeof devname, "%s", dn);
		if (slot_name("/sys/class/drm/card0/device", s, sizeof s) != 0 || strcmp(s, devname))
			FAIL("card0/device/uevent PCI_SLOT_NAME '%s', link names '%s'", s, devname);
		if (pci_parent_of(card, up, sizeof up) != 0 || strcmp(up, dev)) FAIL("walking up from card0 finds '%s', want %s", up, dev);
	} else printf("card0's device is on bus '%s'\n", b);
	if (!is_link("/sys/dev/char/226:0")) FAIL("/sys/dev/char/226:0 is no link");
	if (resolve("/sys/dev/char/226:0", viadev, sizeof viadev) != 0 || strcmp(viadev, card))
		FAIL("/sys/dev/char/226:0 resolves to '%s', card0 is %s", viadev, card);
	snprintf(p, sizeof p, "%s/dev", card);
	if (rdfile(p, s, sizeof s) <= 0 || strcmp(s, "226:0\n")) FAIL("%s/dev says '%s'", card, s);
	printf("card0 %s, its device %s\n", card, dev);
	if (lstat("/sys/class/drm/renderD128", &st) == 0) {
		char r[4096];
		if (resolve("/sys/class/drm/renderD128", r, sizeof r) != 0 || strncmp(r, dev, strlen(dev)))
			FAIL("renderD128 -> '%s', not below %s", r, dev);
	}
}

/* A class directory's entries (block, net): each a link into /sys/devices,
 * subsystem naming the class, a device link (when there is one) to a
 * directory above it, and for block the /sys/dev/block/MAJ:MIN link and
 * /sys/block/NAME (a disk) leading to the same place. */
static int class_checked;
static void check_class(const char *cls)
{
	char dir[64], link[512], real[4096], b[512], p[4200], dv[4096], via[4096], devno[64];
	snprintf(dir, sizeof dir, "/sys/class/%s", cls);
	DIR *d = opendir(dir);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		snprintf(link, sizeof link, "%s/%s", dir, e->d_name);
		if (!is_link(link)) { FAIL("%s is no link into /sys/devices", link); continue; }
		if (resolve(link, real, sizeof real) != 0 || strncmp(real, "/sys/devices/", 13)) { FAIL("%s -> '%s'", link, real); continue; }
		snprintf(p, sizeof p, "%s/subsystem", real);
		if (strcmp(link_base(p, b, sizeof b), cls)) FAIL("%s/subsystem -> '%s'", real, b);
		snprintf(p, sizeof p, "%s/device", real);
		if (is_link(p)) {
			if (resolve(p, dv, sizeof dv) != 0 || strncmp(real, dv, strlen(dv)) || real[strlen(dv)] != '/')
				FAIL("%s/device -> '%s', not a directory above it", real, dv);
		} else if (strncmp(real, "/sys/devices/virtual/", 21) && strcmp(cls, "block") == 0) {
			/* a disk on a device has one; a partition (inside its disk) has not */
			char up[4096];
			snprintf(up, sizeof up, "%s", real);
			*strrchr(up, '/') = 0;
			snprintf(p, sizeof p, "%s/dev", up);
			if (access(p, F_OK) != 0) FAIL("%s has no device link", real);
		}
		if (strcmp(cls, "block") == 0) {
			snprintf(p, sizeof p, "%s/dev", real);
			if (rdfile(p, devno, sizeof devno) > 0) {
				devno[strcspn(devno, "\n")] = 0;
				snprintf(p, sizeof p, "/sys/dev/block/%s", devno);
				if (!is_link(p) || resolve(p, via, sizeof via) != 0 || strcmp(via, real))
					FAIL("%s does not lead to %s", p, real);
			}
			snprintf(p, sizeof p, "/sys/block/%s", e->d_name);
			if (is_link(p) && (resolve(p, via, sizeof via) != 0 || strcmp(via, real))) FAIL("%s does not lead to %s", p, real);
		}
		class_checked++;
	}
	if (d) closedir(d);
}

int main(void)
{
	DIR *d = opendir("/sys/bus/pci/devices");
	if (!d) { printf("FAIL no /sys/bus/pci/devices\n"); return 1; }
	struct dirent *e;
	while ((e = readdir(d)))
		if (e->d_name[0] != '.') one_pci(e->d_name);
	closedir(d);
	if (!pci_checked) printf("no PCI functions\n");
	DIR *r = opendir("/sys/devices");
	int roots = 0;
	while (r && (e = readdir(r))) roots += strncmp(e->d_name, "pci0000:", 8) == 0;
	if (r) closedir(r);
	if (pci_checked && !roots) FAIL("/sys/devices lists no pci0000:BB");
	check_drm();
	check_class("block");
	check_class("net");
	printf("%d PCI functions, %d block and net devices\n", pci_checked, class_checked);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
