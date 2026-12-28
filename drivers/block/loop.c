/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Loop devices, as Linux's: /dev/loopN is a block device whose sectors are a
 * file's bytes, and /dev/loop-control hands out free ones. A disk image is
 * made, mounted and checked this way (mkfs on a file, mount -o loop), and LTP
 * runs every filesystem test on one.
 *
 * The device holds its own open description of the file (vfs_file_reopen), so
 * its reads and writes neither move nor wait on the descriptor it was given.
 * I/O comes through block_read/block_write, already serialised on the
 * device's mutex, which is also what binding and unbinding take. LOOP_CLR_FD
 * lets the file go at once, or with the last close if others hold it open. */
#include <kernel/block.h>
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>

#define LOOP_MAJOR      7
#define LOOP_MIN_COUNT  8     /* made at boot, as Linux's CONFIG_BLK_DEV_LOOP_MIN_COUNT */
#define LOOP_MAX        64
#define LOOP_DEEP       8     /* on top of each other: loop_stands_on() */

/* <linux/loop.h> */
#define LOOP_SET_FD         0x4C00
#define LOOP_CLR_FD         0x4C01
#define LOOP_SET_STATUS     0x4C02
#define LOOP_GET_STATUS     0x4C03
#define LOOP_SET_STATUS64   0x4C04
#define LOOP_GET_STATUS64   0x4C05
#define LOOP_CHANGE_FD      0x4C06
#define LOOP_SET_CAPACITY   0x4C07
#define LOOP_SET_DIRECT_IO  0x4C08
#define LOOP_SET_BLOCK_SIZE 0x4C09
#define LOOP_CONFIGURE      0x4C0A
#define LOOP_CTL_ADD        0x4C80
#define LOOP_CTL_REMOVE     0x4C81
#define LOOP_CTL_GET_FREE   0x4C82

#define LO_FLAGS_READ_ONLY  1
#define LO_FLAGS_AUTOCLEAR  4
#define LO_FLAGS_PARTSCAN   8
#define LO_FLAGS_DIRECT_IO  16
#define LO_SETTABLE         (LO_FLAGS_AUTOCLEAR | LO_FLAGS_PARTSCAN)
#define LO_CLEARABLE        LO_FLAGS_AUTOCLEAR   /* partscan, once on, stays (Linux loop_set_status) */
#define LO_NAME_SIZE        64

struct loop_info64 {
	uint64_t lo_device, lo_inode, lo_rdevice, lo_offset, lo_sizelimit;
	uint32_t lo_number, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
	uint8_t  lo_file_name[LO_NAME_SIZE];
	uint8_t  lo_crypt_name[LO_NAME_SIZE];
	uint8_t  lo_encrypt_key[32];
	uint64_t lo_init[2];
};

/* the old one, x86_64 and arm64 layout (__kernel_old_dev_t is a long there) */
struct loop_info {
	int32_t       lo_number;
	unsigned long lo_device, lo_inode, lo_rdevice;
	int32_t       lo_offset, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
	char          lo_name[LO_NAME_SIZE];
	unsigned char lo_encrypt_key[32];
	unsigned long lo_init[2];
	char          reserved[4];
};

struct loop_config {
	uint32_t fd;
	uint32_t block_size;
	struct loop_info64 info;
	uint64_t reserved[8];
};

typedef struct {
	block_device_t bd;
	int            number;
	vfs_file_t    *file;        /* NULL: not bound */
	uint64_t       offset;      /* bytes of the file before the device's first */
	uint64_t       sizelimit;   /* bytes, 0: to the end of the file */
	uint32_t       flags;       /* LO_FLAGS_* */
	block_device_t *under;      /* the device the file's bytes are on, NULL: none, or no file */
	char           file_name[LO_NAME_SIZE];
} loop_t;

static loop_t   *loops[LOOP_MAX];
static mutex_t   loop_ctl = MUTEX_INIT;   /* adding devices, and binding: one at a time */

static loop_t *loop_of(block_device_t *bd)
{
	return (loop_t *)bd->priv;
}

static uint64_t loop_file_bytes(const vfs_file_t *f)
{
	vfs_inode_t *in = f->inode;
	if (S_ISBLK(in->mode) && in->priv && block_is_device(in->priv))
		return ((block_device_t *)in->priv)->size_blocks * BLOCK_SIZE;
	return in->size;
}

static uint64_t loop_backing_bytes(const loop_t *lo)
{
	uint64_t size = loop_file_bytes(lo->file);
	size = size > lo->offset ? size - lo->offset : 0;
	if (lo->sizelimit && lo->sizelimit < size) size = lo->sizelimit;
	return size;
}

static int loop_read(block_device_t *bd, uint64_t lba, void *buf, uint64_t count)
{
	loop_t *lo = loop_of(bd);
	if (!lo->file || !lo->file->inode->fops || !lo->file->inode->fops->read) return -EIO;
	size_t len = (size_t)(count * BLOCK_SIZE);
	lo->file->pos = (off_t)(lo->offset + lba * BLOCK_SIZE);
	size_t done = 0;
	while (done < len) {
		ssize_t n = vfs_kread(lo->file, (uint8_t *)buf + done, len - done);
		if (n < 0) return -EIO;
		if (n == 0) break;
		done += (size_t)n;
	}
	if (done < len) memset((uint8_t *)buf + done, 0, len - done);   /* a hole past the end reads as zeros */
	return 0;
}

static int loop_write(block_device_t *bd, uint64_t lba, const void *buf, uint64_t count)
{
	loop_t *lo = loop_of(bd);
	if (!lo->file || !lo->file->inode->fops || !lo->file->inode->fops->write) return -EIO;
	if (lo->flags & LO_FLAGS_READ_ONLY) return -EROFS;
	size_t len = (size_t)(count * BLOCK_SIZE);
	lo->file->pos = (off_t)(lo->offset + lba * BLOCK_SIZE);
	size_t done = 0;
	while (done < len) {
		ssize_t n = vfs_kwrite(lo->file, (const uint8_t *)buf + done, len - done);
		if (n <= 0) return -EIO;
		done += (size_t)n;
	}
	return 0;
}

/* The device's writes are the file's: durable once the file is (Linux's
 * lo_req_flush is an fsync of it too). */
static int loop_flush(block_device_t *bd)
{
	loop_t *lo = loop_of(bd);
	return lo->file ? vfs_fsync_inode(lo->file->inode) : 0;
}

static void loop_set_size(loop_t *lo)
{
	lo->bd.size_blocks = lo->file ? loop_backing_bytes(lo) / BLOCK_SIZE : 0;
}

static void loop_flags(loop_t *lo, uint32_t flags)
{
	lo->flags = flags;
	lo->bd.no_scan = !(flags & LO_FLAGS_PARTSCAN);
}

/* Take the file out of the device. Caller holds loop_ctl, and puts the file
 * once it has let go of it: that may be another loop device's last close,
 * which takes loop_ctl too. */
static vfs_file_t *loop_unbind(loop_t *lo)
{
	mutex_lock(&lo->bd.lock);      /* no I/O in flight on the file */
	vfs_file_t *f = lo->file;
	lo->file = NULL;
	lo->under = NULL;
	lo->bd.size_blocks = 0;
	lo->offset = lo->sizelimit = 0;
	loop_flags(lo, 0);
	memset(lo->file_name, 0, sizeof(lo->file_name));
	lo->bd.lba_size = 0;
	lo->bd.ro = 0;
	lo->bd.ro_user = 0;
	mutex_unlock(&lo->bd.lock);
	return f;
}

/* The device a file's bytes are on: the file is its node, or lies in a
 * filesystem on it. NULL: on none. */
static block_device_t *file_under(const vfs_file_t *f)
{
	block_device_t *bd = f->inode && S_ISBLK(f->inode->mode) ? f->inode->priv : f->bdev;
	return bd && block_is_device(bd) ? bd : NULL;
}

static block_device_t *loop_lower(block_device_t *bd, int i)
{
	return i == 0 ? __atomic_load_n(&loop_of(bd)->under, __ATOMIC_ACQUIRE) : NULL;
}

/* lo is about to stand on the file of. The same question for whatever other
 * devices are between the two, mapped disks among them; and from here on others
 * that ask see it. */
static int loop_put_on(loop_t *lo, const vfs_file_t *of)
{
	block_device_t *bd = file_under(of);
	mutex_lock(&block_stack_lock);
	int r = bd ? block_stack_check(&lo->bd, &bd, 1) : 0;
	if (!r) __atomic_store_n(&lo->under, bd, __ATOMIC_RELEASE);
	mutex_unlock(&block_stack_lock);
	return r;
}

/* The loop device a file's bytes are on, or NULL */
static loop_t *loop_under(const vfs_file_t *f)
{
	block_device_t *bd = file_under(f);
	while (bd && bd->parent) bd = bd->parent;
	return bd && loop_owns(bd) ? loop_of(bd) : NULL;
}

/* The most devices that stand on lo, one on the other. Caller holds loop_ctl. */
static int loop_above(const loop_t *lo)
{
	int most = 0;
	for (int i = 0; i < LOOP_MAX; i++) {
		const loop_t *l = loops[i];
		int n = 0;
		for (; l && l != lo && l->file; l = loop_under(l->file)) n++;
		if (l == lo && n > most) most = n;
	}
	return most;
}

/* May lo stand on of? Not on itself, whatever is between them: its I/O would
 * wait for itself. Nor on one without a file, which could be put on lo later.
 * And not on too many, those on lo already (LOOP_CHANGE_FD) counted too: the
 * I/O of each runs on the stack of whoever reads the top one. That is about
 * 1100 bytes a device with an ext2 between them, so 8 take little more than
 * half of 16 KB. Caller holds loop_ctl. */
static int loop_stands_on(const loop_t *lo, const vfs_file_t *of)
{
	int deep = loop_above(lo) + 1;   /* lo itself */
	for (const loop_t *l = loop_under(of); l; l = loop_under(l->file)) {
		if (l == lo) return -EBADF;
		if (!l->file) return -EINVAL;
		if (++deep > LOOP_DEEP) return -ELOOP;
	}
	return of->inode && (S_ISREG(of->inode->mode) || S_ISBLK(of->inode->mode)) ? 0 : -EINVAL;
}

/* Caller holds loop_ctl, has seen that lo has no file, and puts of. */
static int loop_bind(loop_t *lo, vfs_file_t *of, uint32_t flags)
{
	int r = loop_stands_on(lo, of);
	if (r) return r;
	/* a file open for reading only makes a read-only device, as Linux */
	int acc = of->flags & 3;
	if (acc == O_RDONLY || (of->mnt_flags & MS_RDONLY)) flags |= LO_FLAGS_READ_ONLY;
	vfs_file_t *f = vfs_file_reopen(of, (flags & LO_FLAGS_READ_ONLY) ? O_RDONLY : O_RDWR);
	if (!f) return -EINVAL;
	if ((r = loop_put_on(lo, f))) { fput(f); return r; }

	mutex_lock(&lo->bd.lock);
	lo->file = f;
	loop_flags(lo, flags);
	block_new_medium(&lo->bd);
	lo->bd.ro = (flags & LO_FLAGS_READ_ONLY) != 0;
	lo->bd.ro_user = 0;
	loop_set_size(lo);
	mutex_unlock(&lo->bd.lock);
	return 0;
}

static void info64_get(loop_t *lo, struct loop_info64 *i)
{
	memset(i, 0, sizeof(*i));
	vfs_inode_t *in = lo->file->inode;
	i->lo_device    = sdev_encode(lo->file->sdev);
	i->lo_inode     = in->ino;
	i->lo_rdevice   = lo->bd.devno;
	i->lo_offset    = lo->offset;
	i->lo_sizelimit = lo->sizelimit;
	i->lo_number    = (uint32_t)lo->number;
	i->lo_flags     = lo->flags;
	memcpy(i->lo_file_name, lo->file_name, LO_NAME_SIZE);
}

/* Caller holds loop_ctl and has checked lo->file. */
static int info64_set(loop_t *lo, const struct loop_info64 *i)
{
	if (i->lo_encrypt_type || i->lo_encrypt_key_size) return -EINVAL;   /* no crypto, as Linux since 5.x */
	if ((i->lo_offset | i->lo_sizelimit) & (BLOCK_SIZE - 1)) return -EINVAL;
	mutex_lock(&lo->bd.lock);
	lo->offset    = i->lo_offset;
	lo->sizelimit = i->lo_sizelimit;
	loop_flags(lo, (lo->flags & ~LO_CLEARABLE) | (i->lo_flags & LO_SETTABLE));
	memcpy(lo->file_name, i->lo_file_name, LO_NAME_SIZE);
	lo->file_name[LO_NAME_SIZE - 1] = '\0';
	loop_set_size(lo);
	mutex_unlock(&lo->bd.lock);
	return 0;
}

/* LOOP_SET_STATUS64, and the old LOOP_SET_STATUS with its narrower fields */
static int loop_set_status(loop_t *lo, uint32_t cmd, void *ua)
{
	struct loop_info64 i;
	if (cmd == LOOP_SET_STATUS64) {
		if (copy_from_user(&i, ua, sizeof(i))) return -EFAULT;
	} else {
		struct loop_info o;
		if (copy_from_user(&o, ua, sizeof(o))) return -EFAULT;
		memset(&i, 0, sizeof(i));
		i.lo_offset = (uint64_t)(uint32_t)o.lo_offset;
		i.lo_encrypt_type = (uint32_t)o.lo_encrypt_type;
		i.lo_encrypt_key_size = (uint32_t)o.lo_encrypt_key_size;
		i.lo_flags = (uint32_t)o.lo_flags;
		memcpy(i.lo_file_name, o.lo_name, LO_NAME_SIZE);
	}
	mutex_lock(&loop_ctl);
	int r = lo->file ? info64_set(lo, &i) : -ENXIO;
	mutex_unlock(&loop_ctl);
	return r;
}

/* LOOP_GET_STATUS64, and the old LOOP_GET_STATUS (EOVERFLOW past its int offset) */
static int loop_get_status(loop_t *lo, uint32_t cmd, void *ua)
{
	struct loop_info64 i;
	if (!ua) return -EINVAL;
	mutex_lock(&loop_ctl);
	if (!lo->file) { mutex_unlock(&loop_ctl); return -ENXIO; }
	info64_get(lo, &i);
	mutex_unlock(&loop_ctl);
	if (cmd == LOOP_GET_STATUS64) return copy_to_user(ua, &i, sizeof(i)) ? -EFAULT : 0;
	struct loop_info o;
	memset(&o, 0, sizeof(o));
	if (i.lo_offset > 0x7fffffff) return -EOVERFLOW;
	o.lo_number = (int32_t)i.lo_number;
	o.lo_device = (unsigned long)i.lo_device;
	o.lo_inode = (unsigned long)i.lo_inode;
	o.lo_rdevice = (unsigned long)i.lo_rdevice;
	o.lo_offset = (int32_t)i.lo_offset;
	o.lo_flags = (int32_t)i.lo_flags;
	memcpy(o.lo_name, i.lo_file_name, LO_NAME_SIZE);
	return copy_to_user(ua, &o, sizeof(o)) ? -EFAULT : 0;
}

static void loop_last_close(block_device_t *bd);

static int loop_ioctl(block_device_t *bd, uint32_t cmd, uint64_t arg)
{
	loop_t *lo = loop_of(bd);
	void *ua = (void *)(uintptr_t)arg;
	vfs_file_t *of, *left = NULL;   /* the caller's file, and one the device lets go: both put without loop_ctl */
	int r = 0;
	switch (cmd) {
	case LOOP_SET_FD:
	case LOOP_CONFIGURE: {
		struct loop_config c;
		memset(&c, 0, sizeof(c));
		if (cmd == LOOP_CONFIGURE) {
			if (copy_from_user(&c, ua, sizeof(c))) return -EFAULT;
			for (int k = 0; k < 8; k++) if (c.reserved[k]) return -EINVAL;
			if (c.block_size && (c.block_size < 512 || c.block_size > 4096 ||
			                     (c.block_size & (c.block_size - 1)))) return -EINVAL;
		} else {
			c.fd = (uint32_t)arg;
		}
		of = fget(task_current()->fds, (int)c.fd);
		if (!of) return -EBADF;
		mutex_lock(&loop_ctl);
		r = lo->file ? -EBUSY : loop_bind(lo, of, c.info.lo_flags & (LO_FLAGS_READ_ONLY | LO_SETTABLE));
		if (!r && cmd == LOOP_CONFIGURE) {
			r = info64_set(lo, &c.info);
			if (!r && c.block_size) lo->bd.lba_size = c.block_size;
			if (r) left = loop_unbind(lo);
		}
		mutex_unlock(&loop_ctl);
		fput(of);
		fput(left);
		return r;
	}
	case LOOP_CLR_FD:
		/* as Linux: the file goes at once when the caller's is the only open;
		 * open elsewhere too (a mount, udev's probe), with the last close */
		mutex_lock(&loop_ctl);
		if (!lo->file) r = -ENXIO;
		else if (bd->users > 1) lo->flags |= LO_FLAGS_AUTOCLEAR;
		else left = loop_unbind(lo);
		mutex_unlock(&loop_ctl);
		fput(left);
		return r;
	case LOOP_SET_STATUS64:
	case LOOP_SET_STATUS:
		return loop_set_status(lo, cmd, ua);
	case LOOP_GET_STATUS64:
	case LOOP_GET_STATUS:
		return loop_get_status(lo, cmd, ua);
	case LOOP_SET_CAPACITY:
		mutex_lock(&loop_ctl);
		if (!lo->file) r = -ENXIO;
		else { mutex_lock(&bd->lock); loop_set_size(lo); mutex_unlock(&bd->lock); }
		mutex_unlock(&loop_ctl);
		return r;
	case LOOP_SET_DIRECT_IO:
		mutex_lock(&loop_ctl);
		if (!lo->file) r = -ENXIO;
		else if (arg) lo->flags |= LO_FLAGS_DIRECT_IO;   /* the file cache is all there is: same data */
		else lo->flags &= ~LO_FLAGS_DIRECT_IO;
		mutex_unlock(&loop_ctl);
		return r;
	case LOOP_SET_BLOCK_SIZE:
		if (arg < 512 || arg > 4096 || (arg & (arg - 1))) return -EINVAL;
		mutex_lock(&loop_ctl);
		if (!lo->file) r = -ENXIO;
		else lo->bd.lba_size = (uint32_t)arg;
		mutex_unlock(&loop_ctl);
		return r;
	case LOOP_CHANGE_FD: {
		/* Linux allows it only for a read-only device, to a file of the same size */
		of = fget(task_current()->fds, (int)arg);
		if (!of) return -EBADF;
		mutex_lock(&loop_ctl);
		r = !lo->file ? -ENXIO : !(lo->flags & LO_FLAGS_READ_ONLY) ? -EINVAL : loop_stands_on(lo, of);
		if (!r && loop_file_bytes(of) != loop_file_bytes(lo->file)) r = -EINVAL;
		vfs_file_t *nf = r ? NULL : vfs_file_reopen(of, O_RDONLY);
		if (nf && (r = loop_put_on(lo, nf))) {
			left = nf;
		} else if (nf) {
			mutex_lock(&bd->lock);
			left = lo->file;
			lo->file = nf;
			mutex_unlock(&bd->lock);
		} else if (!r) {
			r = -EINVAL;
		}
		mutex_unlock(&loop_ctl);
		fput(of);
		fput(left);
		return r;
	}
	}
	return -ENOTTY;
}

/* The last node closed, or the last mount gone: a device told to go meanwhile goes now. */
static void loop_last_close(block_device_t *bd)
{
	loop_t *lo = loop_of(bd);
	vfs_file_t *left = NULL;
	mutex_lock(&loop_ctl);
	if (lo->file && (lo->flags & LO_FLAGS_AUTOCLEAR) && bd->users == 0) left = loop_unbind(lo);
	mutex_unlock(&loop_ctl);
	fput(left);
}

/* Make loopN if it is not there. Caller holds loop_ctl. */
static int loop_add(int n)
{
	if (n < 0 || n >= LOOP_MAX) return -EINVAL;
	if (loops[n]) return -EEXIST;
	loop_t *lo = kmalloc(sizeof(*lo));
	if (!lo) return -ENOMEM;
	lo->number = n;
	lo->bd.name[0] = 'l'; lo->bd.name[1] = 'o'; lo->bd.name[2] = 'o'; lo->bd.name[3] = 'p';
	int k = 4;
	if (n >= 10) lo->bd.name[k++] = (char)('0' + n / 10);
	lo->bd.name[k++] = (char)('0' + n % 10);
	lo->bd.name[k] = '\0';
	lo->bd.read = loop_read;
	lo->bd.write = loop_write;
	lo->bd.flush = loop_flush;
	lo->bd.cache = BLOCK_CACHE_BACK;
	lo->bd.stacked = 1;
	lo->bd.lower = loop_lower;
	lo->bd.ioctl = loop_ioctl;
	lo->bd.last_close = loop_last_close;
	lo->bd.priv = lo;
	lo->bd.devno = (LOOP_MAJOR << 8) | (uint32_t)n;
	loop_flags(lo, 0);
	if (block_device_register(&lo->bd) != 0) { kfree(lo); return -ENOMEM; }
	lo->bd.ro = 0;   /* a file's bytes: the file's own permissions guard it */
	loops[n] = lo;
	return n;
}

static int loopctl_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	(void)f;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	int r;
	mutex_lock(&loop_ctl);
	switch (cmd) {
	case LOOP_CTL_GET_FREE:
		r = -ENODEV;
		for (int n = 0; n < LOOP_MAX; n++) {
			if (!loops[n]) { r = loop_add(n); break; }
			if (!loops[n]->file) { r = n; break; }
		}
		break;
	case LOOP_CTL_ADD:
		r = loop_add((int)arg);
		break;
	case LOOP_CTL_REMOVE:
		/* the block layer keeps what it registered: an unbound device stays as
		 * a free one, a bound or open one is busy, as on Linux */
		if (arg >= LOOP_MAX || !loops[arg]) r = -ENODEV;
		else if (loops[arg]->file || loops[arg]->bd.users) r = -EBUSY;
		else r = 0;
		break;
	default:
		r = -ENOTTY;
	}
	mutex_unlock(&loop_ctl);
	return r;
}

static vfs_fops_t loopctl_fops = { .ioctl = loopctl_ioctl };

int loop_owns(block_device_t *bd)
{
	return bd && bd->ioctl == loop_ioctl;
}

/* For /sys/block/loopN/loop/: the file's path, 0 when not bound. */
int loop_backing_file(block_device_t *bd, char *buf, size_t cap)
{
	if (!loop_owns(bd) || !cap) return 0;
	loop_t *lo = loop_of(bd);
	mutex_lock(&loop_ctl);
	int bound = lo->file != NULL;
	if (bound) {
		size_t n = strlen(lo->file->path);
		if (n >= cap) n = cap - 1;
		memcpy(buf, lo->file->path, n);
		buf[n] = '\0';
	}
	mutex_unlock(&loop_ctl);
	return bound;
}

void loop_init(void)
{
	block_major_name(LOOP_MAJOR, "loop");
	mutex_lock(&loop_ctl);
	for (int n = 0; n < LOOP_MIN_COUNT; n++) loop_add(n);
	mutex_unlock(&loop_ctl);
	devfs_register_device("loop-control", S_IFCHR | 0660, (dev_t)((10 << 8) | 237), &loopctl_fops);
}

/* One /sys/block/loopN/loop/ file, as Linux's loop_attr_show() (drivers/block/
 * loop.c) prints it: the path, the two byte counts, or a 0/1 flag, newline
 * ended. Linux makes the loop/ directory (loop_sysfs_init) only while a file is
 * bound, so -1 means "no such file" (not a loop device, or unbound). */
int loop_attr(block_device_t *bd, int which, char *buf, size_t cap)
{
	if (!loop_owns(bd) || cap < 32) return -1;
	loop_t *lo = loop_of(bd);
	int n = -1;
	mutex_lock(&loop_ctl);
	if (lo->file) {
		uint64_t v = 0;
		char t[20];
		int k = 0;
		switch (which) {
		case LOOP_ATTR_BACKING: {
			size_t l = strlen(lo->file->path);
			if (l > cap - 2) l = cap - 2;
			memcpy(buf, lo->file->path, l);
			n = (int)l;
			goto done;
		}
		case LOOP_ATTR_OFFSET:    v = lo->offset; break;
		case LOOP_ATTR_SIZELIMIT: v = lo->sizelimit; break;
		case LOOP_ATTR_AUTOCLEAR: v = (lo->flags & LO_FLAGS_AUTOCLEAR) != 0; break;
		case LOOP_ATTR_PARTSCAN:  v = (lo->flags & LO_FLAGS_PARTSCAN) != 0; break;
		case LOOP_ATTR_DIO:       v = (lo->flags & LO_FLAGS_DIRECT_IO) != 0; break;
		default: goto out;
		}
		do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
		n = 0;
		while (k) buf[n++] = t[--k];
done:
		buf[n++] = '\n';
	}
out:
	mutex_unlock(&loop_ctl);
	return n;
}
