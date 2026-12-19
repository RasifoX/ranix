/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* init_module, finit_module and delete_module (x86_64 175, 313, 176).
 *
 * Ranix has no loadable modules: every driver it has is built in. A Linux
 * built without CONFIG_MODULES answers these calls ENOSYS; Ranix answers as a
 * Linux with modules does to a module it cannot load, which tells a caller
 * more and keeps kmod's messages to the point:
 *   - without CAP_SYS_MODULE every call is EPERM, as Linux's may_init_module;
 *   - finit_module checks its flags (EINVAL), its fd (EBADF, also for one not
 *     open for reading) and that it is a regular file (EINVAL), init_module
 *     that its image can be read (EFAULT); then the image is ENOEXEC, "Invalid
 *     module format" in kmod's words: no Linux .ko is code Ranix can run;
 *   - delete_module reads the name (EFAULT) and finds no module of that name
 *     loaded (ENOENT), as Linux says of a built-in one.
 * kmod never gets this far for a module whose function is built in: it finds
 * the name in /lib/modules/$(uname -r)/modules.builtin and reports it built in
 * (docs/DISTRO.md). /proc/modules lists nothing. Included from
 * kernel/syscall.c. */

#define MODULE_INIT_FLAGS 0x7   /* IGNORE_MODVERSIONS, IGNORE_VERMAGIC, COMPRESSED_FILE */

static long sys_init_module(const void *umod, unsigned long len, const char *uargs)
{
	(void)uargs;
	if (!capable_task(task_current(), CAP_SYS_MODULE)) return -EPERM;
	uint8_t head[64];   /* an ELF header's size: shorter is no module */
	if (len < sizeof head) return -ENOEXEC;
	if (!access_ok(umod, len) || copy_from_user(head, umod, sizeof head)) return -EFAULT;
	return -ENOEXEC;
}

static long sys_finit_module(int fd, const char *uargs, int flags)
{
	(void)uargs;
	if (!capable_task(task_current(), CAP_SYS_MODULE)) return -EPERM;
	if (flags & ~MODULE_INIT_FLAGS) return -EINVAL;
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return -EBADF;
	long r = (f->flags & 3) == O_WRONLY ? -EBADF : !S_ISREG(f->inode->mode) ? -EINVAL : -ENOEXEC;
	fput(f);
	return r;
}

static long sys_delete_module(const char *uname, unsigned int flags)
{
	(void)flags;
	if (!capable_task(task_current(), CAP_SYS_MODULE)) return -EPERM;
	char name[56];   /* Linux's MODULE_NAME_LEN */
	long n = strncpy_from_user(name, uname, sizeof name - 1);
	if (n < 0) return -EFAULT;
	return -ENOENT;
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
