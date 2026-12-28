/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* init_module, finit_module and delete_module (x86_64 175, 313, 176).
 *
 * With CONFIG_MODULE_LOAD a file may be kernel code built for exactly this kernel
 * (kernel/module.c, docs/MODULES.md), with CONFIG_DOMAIN a driver that runs outside
 * the kernel (docs/DOMAINS.md); insmod, lsmod and rmmod work on both. The file is
 * copied once and only the copy is looked at. To any other file Ranix answers as a
 * Linux with modules does to a module it cannot load, not ENOSYS, which tells a
 * caller more and keeps kmod's messages to the point:
 *   - without CAP_SYS_MODULE every call is EPERM, as Linux's may_init_module;
 *   - finit_module checks its flags (EINVAL), its fd (EBADF, also for one not
 *     open for reading) and that it is a regular file (EINVAL), init_module
 *     that its image can be read (EFAULT); then a file that is no driver for a
 *     domain is ENOEXEC, "Invalid module format" in kmod's words: no Linux .ko is
 *     code Ranix can run. A driver is loaded when there is a device for it that
 *     nobody drives (ENODEV), once (EEXIST);
 *   - delete_module reads the name (EFAULT) and finds no module of that name
 *     loaded (ENOENT), as Linux says of a built-in one, or one in use (EAGAIN):
 *     a driver in a domain always is, by its device. A module without an exit
 *     function stays (EBUSY);
 *   - after 1 was written to kernel.modules_disabled all three are EPERM.
 * kmod never gets this far for a module whose function is built in: it finds
 * the name in /lib/modules/$(uname -r)/modules.builtin and reports it built in
 * (docs/DISTRO.md). Included from
 * kernel/syscall.c. */

#define MODULE_INIT_FLAGS 0x7   /* IGNORE_MODVERSIONS, IGNORE_VERMAGIC, COMPRESSED_FILE */

#define MODULE_FILE_MAX   (4UL << 20)

/* the largest file any loader here takes; 0: there is none */
static size_t module_file_max(void)
{
	return IS_ENABLED(CONFIG_MODULE_LOAD) ? MODULE_FILE_BYTES_MAX : IS_ENABLED(CONFIG_DOMAIN) ? MODULE_FILE_MAX : 0;
}

/* a module may be tens of megabytes, more than there is in one piece */
static unsigned char *module_buf(size_t len)
{
	return IS_ENABLED(CONFIG_MODULE_LOAD) ? vmap_alloc(len) : vmalloc(len);
}
static void module_buf_free(unsigned char *buf)
{
	if (IS_ENABLED(CONFIG_MODULE_LOAD)) vmap_free(buf); else vfree(buf);
}

static int may_load(void)
{
	return capable_task(task_current(), CAP_SYS_MODULE) && !modules_disabled;
}

/* buf (module_buf) is this function's from here on */
static long module_load(unsigned char *buf, size_t len, const char *uargs)
{
	if (module_is_file(buf, len)) {
		char *args = kmalloc(MODULE_ARGS_MAX);
		long n = args ? strncpy_from_user(args, uargs, MODULE_ARGS_MAX) : -ENOMEM;
		long r = !args ? -ENOMEM : n < 0 ? -EFAULT : n >= MODULE_ARGS_MAX ? -EINVAL : module_load_image(buf, len, args);
		kfree(args);
		module_buf_free(buf);
		return r;
	}
	if (IS_ENABLED(CONFIG_MODULE_LOAD)) {   /* the domain's loader keeps the file, in one piece */
		unsigned char *one = IS_ENABLED(CONFIG_DOMAIN) && len <= MODULE_FILE_MAX ? vmalloc(len) : NULL;
		if (one) memcpy(one, buf, len);
		module_buf_free(buf);
		if (!one) return IS_ENABLED(CONFIG_DOMAIN) && len <= MODULE_FILE_MAX ? -ENOMEM : -ENOEXEC;
		buf = one;
	}
	int r = domain_driver_load(buf, len);
	if (r < 0) vfree(buf);
	return r > 0 ? -EIO : r;
}

static long sys_init_module(const void *umod, unsigned long len, const char *uargs)
{
	if (!may_load()) return -EPERM;
	uint8_t head[64];   /* an ELF header's size: shorter is no module */
	if (len < sizeof head) return -ENOEXEC;
	if (!access_ok(umod, len) || copy_from_user(head, umod, sizeof head)) return -EFAULT;
	if (len > module_file_max()) return -ENOEXEC;
	unsigned char *buf = module_buf(len);
	if (!buf) return -ENOMEM;
	if (copy_from_user(buf, umod, len)) { module_buf_free(buf); return -EFAULT; }
	return module_load(buf, len, uargs);
}

static long sys_finit_module(int fd, const char *uargs, int flags)
{
	if (!may_load()) return -EPERM;
	if (flags & ~MODULE_INIT_FLAGS) return -EINVAL;
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return -EBADF;
	long r = (f->flags & 3) == O_WRONLY ? -EBADF : !S_ISREG(f->inode->mode) ? -EINVAL : 0;
	size_t len = f->inode->size, got = 0;
	unsigned char *buf = NULL;
	if (!r && (!len || len > module_file_max())) r = -ENOEXEC;
	if (!r && !(buf = module_buf(len))) r = -ENOMEM;
	while (!r && got < len) {
		ssize_t n = vfs_file_kpread(f, buf + got, len - got, (off_t)got);
		if (n <= 0) r = n < 0 ? n : -ENOEXEC;
		else got += (size_t)n;
	}
	fput(f);
	if (r) { module_buf_free(buf); return r; }
	return module_load(buf, len, uargs);
}

static long sys_delete_module(const char *uname, unsigned int flags)
{
	if (!may_load()) return -EPERM;
	char name[56];   /* Linux's MODULE_NAME_LEN */
	long n = strncpy_from_user(name, uname, sizeof name - 1);
	if (n < 0) return -EFAULT;
	name[sizeof name - 1] = 0;
	if (domain_driver_loaded(name)) return -EAGAIN;
	return module_unload(name, flags);
}

static int syscall_module(long n, const long *a, long *ret)
{
	switch (n) {
	case SYS_ARCH_INIT_MODULE:   *ret = sys_init_module((const void *)a[0], (unsigned long)a[1], (const char *)a[2]); break;
	case SYS_ARCH_FINIT_MODULE:  *ret = sys_finit_module((int)a[0], (const char *)a[1], (int)a[2]); break;
	case SYS_ARCH_DELETE_MODULE: *ret = sys_delete_module((const char *)a[0], (unsigned int)a[1]); break;
	default:
		return 0;
	}
	return 1;
}
