/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_DEVICE_H
#define KERNEL_DEVICE_H

#include <uapi/types.h>
#include <kernel/vfs.h>

/*
 * Devices that come and go. A device_t of a class has one directory below
 * /sys/devices; the links by which programs find it (/sys/class, /sys/dev/char);
 * its attribute files; its /dev node; and the kernel uevents udev acts on.
 * device_add makes all of it, device_del takes it away. The layout is Linux's,
 * documented in its ABI: a device's directory is inside its parent's, or, on
 * hardware that sysfs shows by its own means (a PCI function), in one named
 * after its class there (0000:00:1b.0/sound/card0); one on neither is below
 * /sys/devices/virtual/CLASS.
 *
 * Lifetime: the owner embeds a device_t, calls device_init, and frees the whole
 * from release(), which runs when the last reference goes: an attribute may be
 * read while its device leaves. After device_del no new attribute call begins.
 *
 * All of these sleep: task context only. kernel/device.c, kernel/fs/sysfs_dev.c.
 */

typedef struct device device_t;

typedef struct dev_attr {
	const char *name;          /* "id" */
	uint16_t    mode;          /* 0444, 0644, 0200 ... */
	/* the file's text into buf; its length or -errno */
	int (*show)(device_t *d, const struct dev_attr *a, char *buf, int cap);
	/* one write, NUL-ended; 0 or -errno */
	int (*store)(device_t *d, const struct dev_attr *a, const char *buf, int len);
	uint16_t    which;         /* the driver's own: one show for many files */
	int         cap;           /* the most it shows, 0: a page */
} dev_attr_t;

struct sysnode;

#define DEVICE_NAME_MAX 48

struct device {
	char        name[DEVICE_NAME_MAX];
	device_t   *parent;
	const char *base;          /* without a parent: its place below /sys ("/devices/pci0000:00/0000:00:04.0");
	                            * NULL: /devices/virtual */
	const char *cls;           /* "sound": /sys/class/sound/NAME */
	uint8_t     on_bus;        /* cls names a bus: /sys/bus/CLS/devices/NAME, and no directory of the class in its base */
	const char *type;          /* DEVTYPE= in its uevent, NULL none */
	const dev_attr_t *const *groups;   /* arrays ended by a NULL name, the list by NULL */
	uint32_t    devt;          /* its number as st_rdev holds it (device_mkdev), 0 none */
	int         devt_valid;    /* a number of its own (0:0 is none) */
	const char *devname;       /* its node below /dev ("snd/controlC0"), NULL none: borrowed */
	uint16_t    devmode;       /* the node's permissions, 0600 or 0660 */
	gid_t       devgid;
	vfs_fops_t *fops;          /* finds the device by the inode's rdev: a node outlives it */
	int       (*uevent)(device_t *d, char *env, int cap);   /* its own KEY=VALUE\n lines */
	void      (*release)(device_t *d);

	/* below here: kernel/device.c's */
	volatile uint32_t refs;
	uint8_t     added;
	uint8_t     holds_parent;  /* a reference on it, from the first device_add to the end */
	struct sysnode *node;
};

/* major and minor as Linux encodes them in st_rdev (minors past 255 too) */
static inline uint32_t device_mkdev(unsigned major, unsigned minor)
{
	return (minor & 0xff) | (major & 0xfff) << 8 | (minor & ~0xffu) << 12;
}
static inline unsigned device_major(uint32_t rdev) { return (rdev & 0xfff00) >> 8; }
static inline unsigned device_minor(uint32_t rdev) { return (rdev & 0xff) | ((rdev >> 12) & ~0xffu); }

void      device_init(device_t *d);               /* one reference, the caller's */
int       device_add(device_t *d);                /* 0 or -errno: then nothing of it is left */
void      device_del(device_t *d);                /* files, links, node gone; "remove" sent */
device_t *device_get(device_t *d);
void      device_put(device_t *d);

/* one event with extra KEY=VALUE\n lines, or NULL */
void device_uevent(device_t *d, const char *action, const char *extra);
/* its directory below /sys; the length, or -1 when it does not fit or is not added */
int  device_path(const device_t *d, char *out, int cap);

/* What the hand-written directories of sysfs.c, drm_sysfs.c and input_sysfs.c
 * ask after their own names: what devices added to directory dir ("/class",
 * "/devices/pci0000:00/0000:00:04.0"). NULL, or -1, for nothing. */
vfs_inode_t *sysfs_dev_lookup(const char *dir, const char *name);
int          sysfs_dev_readdir(const char *dir, uint32_t idx, vfs_dirent_t *out);

/* ---- kernel/fs/sysfs_dev.c, for kernel/device.c ---- */
struct sysnode *sysnode_dir(const char *path);                       /* made with what is missing above it */
struct sysnode *sysnode_mkdir(struct sysnode *parent, const char *name, device_t *d);
void sysnode_attr(struct sysnode *dir, device_t *d, const dev_attr_t *a);
void sysnode_link(struct sysnode *dir, const char *name, const char *target);   /* target below /sys */
void sysnode_unlink(struct sysnode *dir, const char *name);
void sysnode_remove(struct sysnode **at);                            /* it and all below; empty glue above too; *at NULL after */
int  sysnode_where(struct sysnode *const *at, char *out, int cap);   /* its path, or -1 with *at NULL */

#endif
