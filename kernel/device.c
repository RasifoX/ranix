/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Devices that come and go (include/kernel/device.h): what device_add makes
 * for one, in the order Linux makes it, and how device_del undoes it. The files
 * and links are kernel/fs/sysfs_dev.c's, the /dev node devfs's, the event
 * kernel/uevent.c's.
 *
 *   directory      PARENT/NAME, without a parent BASE/CLASS/NAME or
 *                  /devices/virtual/CLASS/NAME
 *   uevent dev     its keys (a write sends an event), "MAJOR:MINOR"
 *   subsystem@     -> /class/CLASS          device@  -> the parent, or BASE
 *   links to it    /class/CLASS/NAME, /dev/char/MAJ:MIN
 */
#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/fs/devfs.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/uevent.h>

#define PATH_CAP 256
#define ENV_CAP  1536

void device_init(device_t *d)
{
	d->refs = 1;
	d->node = NULL;
	d->added = 0;
	d->holds_parent = 0;
}

device_t *device_get(device_t *d)
{
	if (d) atomic_fetch_add32(&d->refs, 1);
	return d;
}

void device_put(device_t *d)
{
	if (!d || atomic_sub_fetch32(&d->refs, 1)) return;
	device_t *up = d->holds_parent ? d->parent : NULL;
	if (d->release) d->release(d);
	device_put(up);
}

int device_path(const device_t *d, char *out, int cap)
{
	return d ? sysnode_where(&d->node, out, cap) : -1;
}

/* ---- events ---- */

static int uevent_env(device_t *d, char *env, int cap)
{
	int n = 0;
	env[0] = 0;
	if (d->devt_valid)
		n = ksnprintf(env, (size_t)cap, "MAJOR=%u\nMINOR=%u\n", device_major(d->devt), device_minor(d->devt));
	if (d->devt_valid && d->devname)
		n += ksnprintf(env + n, (size_t)(cap - n), "DEVNAME=%s\n", d->devname);
	if (d->type) n += ksnprintf(env + n, (size_t)(cap - n), "DEVTYPE=%s\n", d->type);
	if (d->uevent) n += d->uevent(d, env + n, cap - n);
	return n;
}

void device_uevent(device_t *d, const char *action, const char *extra)
{
	char path[PATH_CAP];
	if (device_path(d, path, sizeof path) < 0) return;
	char *env = kmalloc(ENV_CAP);
	if (!env) return;
	int n = uevent_env(d, env, ENV_CAP);
	if (extra) n += ksnprintf(env + n, (size_t)(ENV_CAP - n), "%s", extra);
	uevent_emit(action, path, d->cls, env, (size_t)n);
	kfree(env);
}

static int uevent_show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)a;
	return uevent_env(d, buf, cap);
}

static int uevent_store(device_t *d, const dev_attr_t *a, const char *buf, int len)
{
	(void)a;
	char path[PATH_CAP];
	if (device_path(d, path, sizeof path) < 0) return -ENODEV;
	char *env = kmalloc(ENV_CAP);
	if (!env) return -ENOMEM;
	int n = uevent_env(d, env, ENV_CAP);
	long r = uevent_synth(buf, (size_t)len, path, d->cls, env, (size_t)n);
	kfree(env);
	return r < 0 ? (int)r : 0;
}

static int dev_show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)a;
	return ksnprintf(buf, (size_t)cap, "%u:%u\n", device_major(d->devt), device_minor(d->devt));
}

static const dev_attr_t uevent_attr = { .name = "uevent", .mode = 0644, .show = uevent_show, .store = uevent_store };
static const dev_attr_t dev_numbers = { .name = "dev", .mode = 0444, .show = dev_show };

/* ---- links ---- */

/* the lists d is found in: its class's, and the one of device numbers */
static void in_lists(device_t *d, void (*what)(struct sysnode *dir, const char *name, const char *path), const char *path)
{
	char t[64];
	ksnprintf(t, sizeof t, d->on_bus ? "/bus/%s/devices" : "/class/%s", d->cls);
	what(sysnode_dir(t), d->name, path);
	if (!d->devt_valid) return;
	ksnprintf(t, sizeof t, "%u:%u", device_major(d->devt), device_minor(d->devt));
	what(sysnode_dir("/dev/char"), t, path);
}

static void unlink_it(struct sysnode *dir, const char *name, const char *path)
{
	(void)path;
	sysnode_unlink(dir, name);
}

/* ---- adding and removing ---- */

/* the directory d's own goes into (made when it is not there yet) */
static struct sysnode *home_of(device_t *d)
{
	char t[PATH_CAP];
	if (d->parent) return d->parent->node;
	if (d->on_bus && d->base) return sysnode_dir(d->base);
	ksnprintf(t, sizeof t, "%s/%s", d->base ? d->base : "/devices/virtual", d->cls);
	return sysnode_dir(t);
}

static void attributes(device_t *d)
{
	sysnode_attr(d->node, d, &uevent_attr);
	if (d->devt_valid) sysnode_attr(d->node, d, &dev_numbers);
	for (int g = 0; d->groups && d->groups[g]; g++)
		for (const dev_attr_t *a = d->groups[g]; a->name; a++) sysnode_attr(d->node, d, a);
}

int device_add(device_t *d)
{
	char path[PATH_CAP], to[PATH_CAP];
	d->node = sysnode_mkdir(home_of(d), d->name, d);
	if (!d->node) return -EEXIST;
	if (d->parent && !d->holds_parent) {
		device_get(d->parent);
		d->holds_parent = 1;
	}
	d->added = 1;
	attributes(d);
	ksnprintf(to, sizeof to, d->on_bus ? "/bus/%s" : "/class/%s", d->cls);
	sysnode_link(d->node, "subsystem", to);
	if (d->on_bus) { }                       /* its directory says where it is */
	else if (d->parent && device_path(d->parent, to, sizeof to) >= 0) sysnode_link(d->node, "device", to);
	else if (d->base) sysnode_link(d->node, "device", d->base);
	device_path(d, path, sizeof path);
	in_lists(d, sysnode_link, path);
	if (d->devt_valid && d->devname && d->fops)
		devfs_add(d->devname, S_IFCHR | d->devmode, d->devgid, d->devt, d->fops);
	device_uevent(d, "add", NULL);
	return 0;
}

void device_del(device_t *d)
{
	if (!d->added) return;
	d->added = 0;
	if (d->devt_valid && d->devname && d->fops) devfs_del(d->devname, d->devt);
	in_lists(d, unlink_it, NULL);
	device_uevent(d, "remove", NULL);
	sysnode_remove(&d->node);
}
