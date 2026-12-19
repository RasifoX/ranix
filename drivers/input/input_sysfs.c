/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The input devices in /sys, laid out as Linux's input core lays them out, which
 * is what udev (its input_id builtin), libinput, seatd and Xorg read:
 *
 *   /sys/devices/virtual/input/inputK/
 *       name phys uniq properties modalias uevent  id/{bustype,vendor,product,version}
 *       capabilities/{ev,key,rel,abs,msc,led,snd,ff,sw}  subsystem@ -> class/input
 *       eventN/{dev,uevent,subsystem@,device@ -> ../../inputK}   jsN/ for a joystick
 *   /sys/devices/virtual/input/mice/{dev,uevent,subsystem@}
 *   /sys/class/input/{inputK,eventN,jsN,mice}@ -> ../../devices/virtual/input/...
 *   /sys/dev/char/13:M@ (from drivers/gpu/drm/drm_sysfs.c's dev/char directory)
 *
 * eventN's uevent is MAJOR=13, MINOR=64+N, DEVNAME=input/eventN; inputK's is
 * PRODUCT, NAME, PHYS, PROP, EV, KEY, ... MODALIAS (drivers/input/input_dev.c
 * writes both, and the uevents sent when a device comes and goes). A write of
 * "add" to a uevent file sends the event again (udevadm trigger).
 *
 * event0, the merged keyboard stream the Ranix desk reads, has no directory:
 * it is no device, and udev must not hand it to libinput beside the real ones.
 * Everything is generated on lookup; a device that left is not found.
 */
#include <kernel/vfs.h>
#include <kernel/input_dev.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/uevent.h>

struct input_dev *input_dev_slot(int slot);
int input_dev_number(struct input_dev *d);
int input_dev_event_index(struct input_dev *d);
const input_dev_info_t *input_dev_info(struct input_dev *d);
uint64_t input_dev_evbits(struct input_dev *d);
int input_dev_node_uevent(struct input_dev *d, int js, char *o, int cap);
int input_dev_devpath(struct input_dev *d, int node, char *o, int cap);

/* what an inode is: kind, the device's slot, and the device's number (so an
 * inode of a device that left and whose slot was taken finds nothing) */
enum {
	K_VIRTUAL = 1, K_VINPUT, K_CLASS, K_DEV, K_INPUT, K_ID, K_CAPS, K_EVENT, K_JS, K_MICE,
	F_FIRST,
	F_NAME = F_FIRST, F_PHYS, F_UNIQ, F_PROPS, F_MODALIAS, F_UEVENT,
	F_BUSTYPE, F_VENDOR, F_PRODUCT, F_VERSION,
	F_CEV, F_CKEY, F_CREL, F_CABS, F_CMSC, F_CLED, F_CSND, F_CFF, F_CSW,
	F_EDEV, F_EUEVENT, F_JDEV, F_JUEVENT, F_MDEV, F_MUEVENT,
	L_FIRST,
	L_SUBSYS = L_FIRST, L_SUBSYS_NODE, L_CLASS_INPUT, L_CLASS_EVENT, L_CLASS_JS, L_CLASS_MICE, L_DEVICE, L_DEVCHAR,
};

#define PRIV(kind, slot, num) ((uint64_t)(kind) | (uint64_t)(slot) << 8 | (uint64_t)(uint32_t)(num) << 16)
#define P_KIND(p) ((int)((p) & 0xff))
#define P_SLOT(p) ((int)(((p) >> 8) & 0xff))
#define P_NUM(p)  ((int)((p) >> 16))

static vfs_iops_t dir_iops, link_iops;
static vfs_fops_t file_fops, dir_fops;
static uint64_t ino_next = 0xd3000000ULL;

static uint32_t kind_mode(int k)
{
	if (k < F_FIRST) return S_IFDIR | 0555;
	if (k >= L_FIRST) return S_IFLNK | 0777;
	if (k == F_UEVENT || k == F_EUEVENT || k == F_JUEVENT || k == F_MUEVENT) return S_IFREG | 0644;
	return S_IFREG | 0444;
}

static vfs_inode_t *mk(uint64_t priv)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	int k = P_KIND(priv);
	in->ino = ino_next++;
	in->refcount = 1;
	in->priv = (void *)(uintptr_t)priv;
	in->priv_static = 1;
	in->mode = kind_mode(k);
	if (k < F_FIRST) {
		in->nlink = 2; in->iops = &dir_iops; in->fops = &dir_fops; in->no_cache = 1;
	} else if (k < L_FIRST) {
		in->nlink = 1; in->fops = &file_fops; in->size = 4096;
	} else {
		in->nlink = 1; in->iops = &link_iops;
	}
	return in;
}

/* the device an inode names, if it is still the same one */
static struct input_dev *dev_of(uint64_t p)
{
	struct input_dev *d = input_dev_slot(P_SLOT(p));
	return d && input_dev_number(d) == P_NUM(p) ? d : NULL;
}

static int put_dec(char *o, int v)
{
	char t[12]; int n = 0, i = 0;
	if (v < 0) { o[i++] = '-'; v = -v; }
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) o[i++] = t[--n];
	o[i] = 0;
	return i;
}

static int cat(char *o, const char *a, int num)
{
	int n = (int)strlen(a);
	memcpy(o, a, (size_t)n);
	return n + (num >= 0 ? put_dec(o + n, num) : (o[n] = 0, 0));
}

/* ---- directories ---- */

typedef struct { const char *name; int kind; } ent_t;
static const ent_t ents_input[] = {
	{ "name", F_NAME }, { "phys", F_PHYS }, { "uniq", F_UNIQ }, { "properties", F_PROPS },
	{ "modalias", F_MODALIAS }, { "uevent", F_UEVENT }, { "id", K_ID }, { "capabilities", K_CAPS },
	{ "subsystem", L_SUBSYS },
};
static const ent_t ents_id[] = {
	{ "bustype", F_BUSTYPE }, { "vendor", F_VENDOR }, { "product", F_PRODUCT }, { "version", F_VERSION },
};
static const ent_t ents_caps[] = {
	{ "ev", F_CEV }, { "key", F_CKEY }, { "rel", F_CREL }, { "abs", F_CABS }, { "msc", F_CMSC },
	{ "led", F_CLED }, { "snd", F_CSND }, { "ff", F_CFF }, { "sw", F_CSW },
};
static const ent_t ents_event[] = { { "dev", F_EDEV }, { "uevent", F_EUEVENT }, { "subsystem", L_SUBSYS_NODE }, { "device", L_DEVICE } };
static const ent_t ents_js[]    = { { "dev", F_JDEV }, { "uevent", F_JUEVENT }, { "subsystem", L_SUBSYS_NODE }, { "device", L_DEVICE } };
static const ent_t ents_mice[]  = { { "dev", F_MDEV }, { "uevent", F_MUEVENT }, { "subsystem", L_SUBSYS } };

static const ent_t *fixed(int kind, int *n)
{
#define R(a) do { *n = (int)(sizeof(a) / sizeof(a[0])); return a; } while (0)
	switch (kind) {
	case K_ID:    R(ents_id);
	case K_CAPS:  R(ents_caps);
	case K_EVENT: R(ents_event);
	case K_JS:    R(ents_js);
	case K_MICE:  R(ents_mice);
	}
#undef R
	*n = 0;
	return NULL;
}

/* The listed devices' entries of a dir that has one or more per device: the
 * i-th, by name and kind, walking the slots. -1 past the end. */
static int dev_entry(int kind, uint32_t i, char *name, uint64_t *priv)
{
	uint32_t k = 0;
	for (int s = 0; s < INPUT_DEV_MAX; s++) {
		struct input_dev *d = input_dev_slot(s);
		if (!d) continue;
		int num = input_dev_number(d), ev = input_dev_event_index(d), js = input_dev_info(d)->joystick;
		for (int w = 0; w < 3; w++) {
			if (w == 2 && !js) continue;
			if (kind == K_VINPUT && w) continue;              /* devices/virtual/input: inputK only */
			if (kind == K_DEV && w != 1) continue;            /* dev/char: the event nodes */
			if (k++ != i) continue;
			if (kind == K_DEV) {
				cat(name, "13:", 64 + ev);
				*priv = PRIV(L_DEVCHAR, s, num);
			} else if (w == 0) {
				cat(name, "input", num);
				*priv = PRIV(kind == K_CLASS ? L_CLASS_INPUT : K_INPUT, s, num);
			} else if (w == 1) {
				cat(name, "event", ev);
				*priv = PRIV(L_CLASS_EVENT, s, num);
			} else {
				cat(name, "js", ev - 1);
				*priv = PRIV(L_CLASS_JS, s, num);
			}
			return 0;
		}
	}
	if (kind == K_CLASS || kind == K_VINPUT) {               /* then mice */
		if (k == i) {
			strcpy(name, "mice");
			*priv = PRIV(kind == K_CLASS ? L_CLASS_MICE : K_MICE, 0, 0);
			return 0;
		}
	}
	return -1;
}

/* inputK's own entries: the fixed files, then eventN and jsN */
static int input_entry(uint64_t p, uint32_t i, char *name, uint64_t *priv)
{
	int n = (int)(sizeof ents_input / sizeof ents_input[0]);
	struct input_dev *d = dev_of(p);
	if (!d) return -1;
	if ((int)i < n) {
		strcpy(name, ents_input[i].name);
		*priv = PRIV(ents_input[i].kind, P_SLOT(p), P_NUM(p));
		return 0;
	}
	if ((int)i == n) {
		cat(name, "event", input_dev_event_index(d));
		*priv = PRIV(K_EVENT, P_SLOT(p), P_NUM(p));
		return 0;
	}
	if ((int)i == n + 1 && input_dev_info(d)->joystick) {
		cat(name, "js", input_dev_event_index(d) - 1);
		*priv = PRIV(K_JS, P_SLOT(p), P_NUM(p));
		return 0;
	}
	return -1;
}

static int entry(uint64_t p, uint32_t i, char *name, uint64_t *priv)
{
	int kind = P_KIND(p);
	switch (kind) {
	case K_VIRTUAL:
		if (i) return -1;
		strcpy(name, "input");
		*priv = PRIV(K_VINPUT, 0, 0);
		return 0;
	case K_VINPUT: case K_CLASS: case K_DEV:
		return dev_entry(kind, i, name, priv);
	case K_INPUT:
		return input_entry(p, i, name, priv);
	}
	int n;
	const ent_t *e = fixed(kind, &n);
	if (!e || (int)i >= n) return -1;
	if (kind != K_MICE && !dev_of(p)) return -1;
	strcpy(name, e[i].name);
	*priv = PRIV(e[i].kind, P_SLOT(p), P_NUM(p));
	return 0;
}

static vfs_inode_t *dir_lookup(vfs_inode_t *dir, const char *name)
{
	uint64_t p = (uint64_t)(uintptr_t)dir->priv, cp;
	char nm[32];
	for (uint32_t i = 0; entry(p, i, nm, &cp) == 0; i++)
		if (strcmp(nm, name) == 0) return mk(cp);
	if (P_KIND(p) == K_VIRTUAL) return sysfs_virtual_lookup(name);   /* block, net */
	return NULL;
}

static int dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	uint64_t p = (uint64_t)(uintptr_t)dir->priv, cp;
	char nm[32];
	if (P_KIND(p) == K_VIRTUAL && idx >= 1) {   /* after input/: sysfs.c's block, net */
		if (sysfs_virtual_readdir(idx - 1, out) != 0) return -1;
		out->next_off = idx + 1;
		return 0;
	}
	if (entry(p, idx, nm, &cp) != 0) return -1;
	out->ino = 0xd3f00000ULL + idx;
	out->mode = kind_mode(P_KIND(cp));
	out->next_off = idx + 1;
	memcpy(out->name, nm, strlen(nm) + 1);
	return 0;
}

/* ---- links ---- */

static int link_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	uint64_t p = (uint64_t)(uintptr_t)in->priv;
	char t[96];
	struct input_dev *d = dev_of(p);
	int n = 0;
	switch (P_KIND(p)) {
	case L_SUBSYS: case L_SUBSYS_NODE:
		/* up to /sys from devices/virtual/input/X (inputK, mice) or from X/eventN */
		strcpy(t, P_KIND(p) == L_SUBSYS ? "../../../../class/input" : "../../../../../class/input");
		n = (int)strlen(t);
		break;
	case L_CLASS_INPUT: case L_CLASS_EVENT: case L_CLASS_JS:
		if (!d) return -ENOENT;
		n = cat(t, "../../devices/virtual/input/input", input_dev_number(d));
		if (P_KIND(p) == L_CLASS_EVENT) n += cat(t + n, "/event", input_dev_event_index(d));
		if (P_KIND(p) == L_CLASS_JS) n += cat(t + n, "/js", input_dev_event_index(d) - 1);
		break;
	case L_CLASS_MICE:
		strcpy(t, "../../devices/virtual/input/mice");
		n = (int)strlen(t);
		break;
	case L_DEVICE:
		if (!d) return -ENOENT;
		n = cat(t, "../../input", input_dev_number(d));
		break;
	case L_DEVCHAR:
		if (!d) return -ENOENT;
		n = cat(t, "../../devices/virtual/input/input", input_dev_number(d));
		n += cat(t + n, "/event", input_dev_event_index(d));
		break;
	default:
		return -ENOENT;
	}
	if ((size_t)n >= sz) n = (int)sz - 1;
	memcpy(buf, t, (size_t)n);
	buf[n] = 0;
	return 0;
}

/* ---- files ---- */

static int gen(uint64_t p, char *o, int cap)
{
	int k = P_KIND(p);
	if (k == F_MDEV) return (int)(strcpy(o, "13:63\n"), 6);
	if (k == F_MUEVENT) { const char *s = "MAJOR=13\nMINOR=63\nDEVNAME=input/mice\n"; strcpy(o, s); return (int)strlen(s); }
	struct input_dev *d = dev_of(p);
	if (!d) return -ENODEV;
	const input_dev_info_t *in = input_dev_info(d);
	uint64_t v[INPUT_DEV_KEYS / 64] = { 0 };
	int max = 0, n = 0;
	switch (k) {
	case F_NAME: case F_PHYS: case F_UNIQ: {
		const char *s = k == F_NAME ? in->name : k == F_PHYS ? in->phys : in->uniq;
		n = (int)strlen(s);
		memcpy(o, s, (size_t)n);
		o[n++] = '\n';
		return n;
	}
	case F_MODALIAS:
		n = input_dev_modalias(d, o, cap - 1);
		o[n++] = '\n';
		return n;
	case F_UEVENT:  return input_dev_uevent_text(d, o, cap);
	case F_EUEVENT: return input_dev_node_uevent(d, 0, o, cap);
	case F_JUEVENT: return input_dev_node_uevent(d, 1, o, cap);
	case F_EDEV: case F_JDEV:
		n = cat(o, "13:", k == F_EDEV ? 64 + input_dev_event_index(d) : input_dev_event_index(d) - 1);
		o[n++] = '\n';
		return n;
	case F_BUSTYPE: case F_VENDOR: case F_PRODUCT: case F_VERSION: {
		uint16_t x = k == F_BUSTYPE ? in->bustype : k == F_VENDOR ? in->vendor : k == F_PRODUCT ? in->product : in->version;
		const char *h = "0123456789abcdef";
		for (int s = 12; s >= 0; s -= 4) o[n++] = h[(x >> s) & 15];
		o[n++] = '\n';
		return n;
	}
	case F_PROPS: v[0] = in->propbits; max = 0x1f; break;
	case F_CEV:  v[0] = input_dev_evbits(d); max = 0x1f; break;
	case F_CKEY: memcpy(v, in->keybits, sizeof v); max = 0x2ff; break;
	case F_CREL: v[0] = in->relbits; max = 0x0f; break;
	case F_CABS: v[0] = in->absbits; max = 0x3f; break;
	case F_CMSC: v[0] = in->mscbits; max = 0x07; break;
	case F_CLED: v[0] = in->ledbits; max = 0x0f; break;
	case F_CSND: max = 0x07; break;
	case F_CFF:  max = 0x7f; break;
	case F_CSW:  v[0] = in->swbits; max = 0x10; break;
	default: return 0;
	}
	n = input_dev_bitmap_text(o, v, max);
	o[n++] = '\n';
	return n;
}

static ssize_t file_read(vfs_file_t *f, void *buf, size_t len)
{
	char *tmp = kmalloc(1536);
	if (!tmp) return -ENOMEM;
	int n = gen((uint64_t)(uintptr_t)f->inode->priv, tmp, 1536);
	ssize_t r = 0;
	if (n < 0) r = n;
	else if (f->pos < n) {
		size_t c = (size_t)(n - f->pos);
		if (c > len) c = len;
		if (copy_fop_to_user(buf, tmp + f->pos, c) != 0) r = -EFAULT;
		else { f->pos += (off_t)c; r = (ssize_t)c; }
	}
	kfree(tmp);
	return r;
}

/* udevadm trigger: "add" (or "change", ...) to a uevent file sends that event again */
static ssize_t file_write(vfs_file_t *f, const void *buf, size_t len)
{
	uint64_t p = (uint64_t)(uintptr_t)f->inode->priv;
	int k = P_KIND(p);
	if (k != F_UEVENT && k != F_EUEVENT && k != F_JUEVENT && k != F_MUEVENT) return -EACCES;
	char text[256], path[80];
	if (len >= sizeof text) return -EINVAL;
	if (copy_fop_from_user(text, buf, len) != 0) return -EFAULT;
	char *env = kmalloc(1536);
	if (!env) return -ENOMEM;
	long r;
	if (k == F_MUEVENT) {
		int n = gen(p, env, 1536);
		r = uevent_synth(text, len, "/devices/virtual/input/mice", "input", env, (size_t)n);
	} else {
		struct input_dev *d = dev_of(p);
		int n = gen(p, env, 1536);
		if (!d || n < 0) { kfree(env); return -ENODEV; }
		input_dev_devpath(d, k == F_UEVENT ? 0 : k == F_EUEVENT ? 1 : 2, path, sizeof path);
		r = uevent_synth(text, len, path, "input", env, (size_t)n);
	}
	kfree(env);
	return r;
}

static vfs_iops_t dir_iops  = { .lookup = dir_lookup, .readdir = dir_readdir };
static vfs_iops_t link_iops = { .readlink = link_readlink };
static vfs_fops_t file_fops = { .read = file_read, .write = file_write };
static vfs_fops_t dir_fops  = { 0 };

/* /sys/class/input and /sys/devices/virtual */
vfs_inode_t *input_sysfs_root(const char *which)
{
	return mk(PRIV(strcmp(which, "class/input") == 0 ? K_CLASS : K_VIRTUAL, 0, 0));
}

/* /sys/dev/char's input entries, after DRM's: "13:M" by name or by index */
vfs_inode_t *input_sysfs_devchar_lookup(const char *name)
{
	char nm[32];
	uint64_t cp;
	for (uint32_t i = 0; dev_entry(K_DEV, i, nm, &cp) == 0; i++)
		if (strcmp(nm, name) == 0) return mk(cp);
	return NULL;
}

int input_sysfs_devchar_readdir(uint32_t idx, vfs_dirent_t *out)
{
	char nm[32];
	uint64_t cp;
	if (dev_entry(K_DEV, idx, nm, &cp) != 0) return -1;
	out->ino = 0xd3e00000ULL + idx;
	out->mode = S_IFLNK | 0777;
	memcpy(out->name, nm, strlen(nm) + 1);
	return 0;
}
