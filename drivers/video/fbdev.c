/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/vfs.h>
#include <kernel/fb.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/lib/string.h>
#include <kernel/mm/mmu.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>
#include <asm/cpu.h>
#include <kernel/init.h>
#include <kernel/errno.h>


#define FBIOGET_VSCREENINFO 0x4600
#define FBIOGET_FSCREENINFO 0x4602

/* the caller's layout (uapi/linux/fb.h): the two addresses are unsigned
 * longs, so the struct is 68 bytes on a 32-bit arch and 80 on a 64-bit one */
struct fb_fix_screeninfo {
	char id[16];
	unsigned long smem_start;
	uint32_t smem_len;
	uint32_t type;
	uint32_t type_aux;
	uint32_t visual;
	uint16_t xpanstep;
	uint16_t ypanstep;
	uint16_t ywrapstep;
	uint32_t line_length;
	unsigned long mmio_start;
	uint32_t mmio_len;
	uint32_t accel;
	uint16_t capabilities;
	uint16_t reserved[2];
};
_Static_assert(sizeof(struct fb_fix_screeninfo) == (sizeof(long) == 8 ? 80 : 68),
               "struct fb_fix_screeninfo must match the user ABI");

struct fb_var_screeninfo {
	uint32_t xres;
	uint32_t yres;
	uint32_t xres_virtual;
	uint32_t yres_virtual;
	uint32_t xoffset;
	uint32_t yoffset;
	uint32_t bits_per_pixel;
	uint32_t grayscale;
	struct { uint32_t offset, length, msb_right; } red, green, blue, transp;
	uint32_t nonstd;
	uint32_t activate;
	uint32_t height;
	uint32_t width;
	uint32_t accel_flags;
	uint32_t pixclock;
	uint32_t left_margin, right_margin, upper_margin, lower_margin;
	uint32_t hsync_len, vsync_len;
	uint32_t sync;
	uint32_t vmode;
	uint32_t reserved[6];
};

static uint64_t fbdev_mmap(vfs_file_t *file, off_t offset)
{
	(void)file;
	if (!global_fb_phys) return 0;
	if (offset >= global_fb.fb_size) return 0;
	return global_fb_phys + offset;
}


static int fbdev_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	(void)file;
	if (cmd == FBIOGET_VSCREENINFO) {
		struct fb_var_screeninfo v = {0};
		v.xres = global_fb.width;
		v.yres = global_fb.height;
		v.xres_virtual = global_fb.width;
		v.yres_virtual = global_fb.virt_height ? global_fb.virt_height : global_fb.height;
		v.bits_per_pixel = global_fb.depth;
		v.red.length = 8; v.red.offset = 16;
		v.green.length = 8; v.green.offset = 8;
		v.blue.length = 8; v.blue.offset = 0;
		v.transp.length = 8; v.transp.offset = 24;
		if (copy_to_user((void *)(uintptr_t)arg, &v, sizeof(v)) != 0) return -14;
		return 0;
	}
	if (cmd == FBIOGET_FSCREENINFO) {
		struct fb_fix_screeninfo f = {0};
		memcpy(f.id, "ranixfb", 8);
		f.smem_start = (unsigned long)global_fb_phys;
		f.smem_len = global_fb.fb_size;
		f.line_length = global_fb.pitch;
		if (copy_to_user((void *)(uintptr_t)arg, &f, sizeof(f)) != 0) return -14;
		return 0;
	}
	if (cmd == 0x80204612) {                   /* FBIOGET_VBLANK */
		uint32_t total = 0;
		int line = igd_scanline(&total);
		if (line < 0) return -25;
		struct { uint32_t flags, count, vcount, hcount, reserved[4]; } v = {0};
		v.flags = 0x10;                        /* FB_VBLANK_HAVE_VCOUNT */
		v.vcount = (uint32_t)line;
		v.hcount = total;                      /* lines in a frame, not the usual meaning */
		if (copy_to_user((void *)(uintptr_t)arg, &v, sizeof(v)) != 0) return -14;
		return 0;
	}
	return -25;
}

/* read(), write() and lseek() of the pixels, as Linux's fb_read/fb_write:
 * fbDOOM, `cat shot > /dev/fb0` and fbcat use them instead of mmap. A write
 * that starts past the end is EFBIG, one that runs over it is cut there
 * and, when nothing more fits, ENOSPC. */
static ssize_t fbdev_read(vfs_file_t *file, void *buf, size_t len)
{
	uint64_t total = global_fb.fb_size, p = (uint64_t)file->pos;
	if (!global_fb.fb || p >= total) return 0;
	if (len > total - p) len = (size_t)(total - p);
	fb_tty_drain();      /* the console's text as of now */
	if (fop_copy_to(buf, (uint8_t *)global_fb.fb + p, len)) return -EFAULT;
	file->pos += (off_t)len;
	return (ssize_t)len;
}

static ssize_t fbdev_write(vfs_file_t *file, const void *buf, size_t len)
{
	uint64_t total = global_fb.fb_size, p = (uint64_t)file->pos;
	int err = 0;
	if (!global_fb.fb) return -ENODEV;
	if (p > total) return -EFBIG;
	if (len > total) { err = -EFBIG; len = (size_t)total; }
	if (len + p > total) {
		if (!err) err = -ENOSPC;
		len = (size_t)(total - p);
	}
	if (len && fop_copy_from((uint8_t *)global_fb.fb + p, buf, len)) return -EFAULT;
	file->pos += (off_t)len;
	return len ? (ssize_t)len : err;
}

static off_t fbdev_seek(vfs_file_t *file, off_t off, int whence)
{
	off_t np;
	switch (whence) {   /* default_llseek: the node's size is 0 */
	case 0: np = off; break;
	case 1: np = file->pos + off; break;
	case 2: np = off; break;
	default: return -EINVAL;
	}
	if (np < 0) return -EINVAL;
	file->pos = np;
	return np;
}

static vfs_fops_t fbdev_fops = {
	.read  = fbdev_read,
	.write = fbdev_write,
	.seek  = fbdev_seek,
	.mmap  = fbdev_mmap,
	/* Device memory, not ours to refcount or free: shared across fork, and
	 * never handed to the page allocator when a mapping goes away. */
	.mmap_keep_pages = 1,
	.mmap_wc = 1,
	.ioctl = fbdev_ioctl,
};

void fbdev_init(void)
{
	if (global_fb_phys) {
		devfs_register_device_gid("fb0", S_IFCHR | 0660, DEVFS_GID_VIDEO, 0x1d00, &fbdev_fops);
	}
}
