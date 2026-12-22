/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/kexec.h>
#include <kernel/tty/serial_core.h>
#include <kernel/pathbuf.h>
#include <kernel/pid_namespace.h>
#include <kernel/capabilities.h>
#include <kernel/user_namespace.h>
#include <kernel/block.h>
#include <kernel/cpumask.h>
#include <kernel/mm/vm.h>
#include <kernel/proc.h>
#include <kernel/claim.h>
#include <kernel/sysrq.h>
#include <kernel/kprintf.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/smp.h>
#include <kernel/csprng.h>
#include <kernel/errno.h>

/* ── statfs ──────────────────────────────────────────────── */
#include <kernel/statfs.h>


/* filesystem-type → statfs f_type magic (Linux values, what programs branch on) */
static long fstype_to_magic(const char *fs)
{
	if (!fs) return 0x858458f6;
	if (!strcmp(fs, "proc"))     return 0x9fa0;
	if (!strcmp(fs, "sysfs"))    return 0x62656572;
	if (!strcmp(fs, "ext2") || !strcmp(fs, "ext4")) return 0xEF53;
	if (!strcmp(fs, "vfat") || !strcmp(fs, "fat"))  return 0x4d44;
	if (!strcmp(fs, "iso9660"))  return 0x9660;
	if (!strcmp(fs, "exfat"))    return 0x2011BAB0;
	if (!strcmp(fs, "ntfs"))     return 0x5346544e;
	if (!strcmp(fs, "tmpfs"))    return 0x01021994;
	if (!strcmp(fs, "cgroup2"))  return 0x63677270;
	if (!strcmp(fs, "hugetlbfs")) return 0x958458f6;   /* HUGETLBFS_MAGIC */
	if (!strcmp(fs, "devfs") || !strcmp(fs, "devtmpfs")) return 0x1cd1;
	return 0x858458f6; /* RAMFS_MAGIC */
}

static void fill_statfs(kernel_statfs_t *st, const char *fs)
{
	memset(st, 0, sizeof(*st));
	st->f_type    = fstype_to_magic(fs);
	st->f_bsize   = 4096;
	st->f_blocks  = 1024;          /* block counts are still nominal (no per-fs statfs op yet) */
	st->f_bfree   = 512;
	st->f_bavail  = 512;
	st->f_files   = 1024;
	st->f_ffree   = 512;
	st->f_namelen = 255;
}

/* overlay the nominal counts with a filesystem's real statfs op, if it has one */
static void apply_fs_statfs(kernel_statfs_t *st, const vfs_statfs_t *vs)
{
	st->f_bsize  = vs->bsize ? (long)vs->bsize : st->f_bsize;
	st->f_frsize = st->f_bsize;
	st->f_blocks = vs->blocks;
	st->f_bfree  = vs->bfree;
	st->f_bavail = vs->bavail;
	st->f_files  = vs->files;
	st->f_ffree  = vs->ffree;
	if (vs->namelen) st->f_namelen = vs->namelen;
}

/* to the caller's struct: want 0 is statfs/fstatfs, else statfs64's size
 * argument, which must be the struct's (Linux: EINVAL) */
__attribute__((weak)) long arch_statfs_out(void *ubuf, unsigned long want, const kernel_statfs_t *st)
{
	if (want && want != sizeof(*st)) return -EINVAL;
	return copy_to_user(ubuf, st, sizeof(*st)) ? -EFAULT : 0;
}

/* f_flags, as Linux's calculate_f_flags: ST_VALID and the mount's flags as ST_*
 * (Ranix left it 0: statvfs never said read-only; LTP mount03) */
static long statfs_flags(unsigned long m)
{
	long r = 0x20 /* ST_VALID */ | (long)(m & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME));
	if (!(m & (MS_NOATIME | MS_STRICTATIME))) r |= 0x1000;   /* ST_RELATIME */
	if (m & MS_NOSYMFOLLOW) r |= 0x2000;   /* ST_NOSYMFOLLOW */
	return r;
}

static long sys_statfs(const char *path, unsigned long want, void *buf)
{
	if (!buf) return -EFAULT;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	const char *fs = "ramfs";
	int r = resolve_path(kp, -100 /*AT_FDCWD*/, path);
	if (r) return r;
	vfs_stat_t ls;
	if (vfs_stat(kp, &ls) != 0) return -ENOENT;
	fs = vfs_path_fstype(kp);
	kernel_statfs_t st;
	fill_statfs(&st, fs);
	vfs_statfs_t vs;
	if (vfs_statfs_path(kp, &vs) == 0) apply_fs_statfs(&st, &vs);
	if (task_current()->walk_denied) return -ENOENT;
	st.f_flags = statfs_flags(vfs_path_mnt_flags(kp));
	return arch_statfs_out(buf, want, &st);
}

static long sys_fstatfs(int fd, unsigned long want, void *buf)
{
	if (!buf) return -EFAULT;
	const char *fs = "ramfs";
	vfs_file_t *f = fget_raw(task_current()->fds, fd);
	if (!f) return -EBADF;
	const char *mfs = vfs_file_fstype(f);   /* the mount it came through, as Linux */
	if (mfs) fs = mfs;
	else if (f->path[0] == '/') fs = vfs_path_fstype(f->path);
	kernel_statfs_t st;
	fill_statfs(&st, fs);
	if (f->inode) {
		vfs_statfs_t vs;
		if (vfs_statfs_inode(f->inode, &vs) == 0) apply_fs_statfs(&st, &vs);
		/* a namespace file is nsfs's, as Linux (systemd 262's machine-id-commit
		 * checks the namespace fd it returns to and failed with EUCLEAN) */
		if (f->inode->nsfs) st.f_type = 0x6e736673;   /* NSFS_MAGIC */
	}
	st.f_flags = statfs_flags(f->mnt_flags);
	fput(f);
	return arch_statfs_out(buf, want, &st);
}

/* ustat(2): the free counts of the filesystem whose st_dev is dev. The struct is
 * Linux's own per arch (x86_64 pads after f_tfree; o32 is 20 bytes), so the
 * native types lay it out right. dev is decoded as the stat encoding in
 * syscall_io.c encodes it (sdev_encode). */
struct kernel_ustat {
	int32_t       f_tfree;     /* free blocks, in the filesystem's block size */
	unsigned long f_tinode;    /* free inodes */
	char          f_fname[6];
	char          f_fpack[6];
};

static __attribute__((unused)) long sys_ustat(unsigned int dev, void *ubuf)
{
	vfs_statfs_t vs;
	long r = vfs_statfs_sdev(sdev_decode(dev), &vs);
	if (r) return r;
	if (!vs.blocks && !vs.files) { vs.bfree = 512; vs.ffree = 512; }   /* no statfs op: the nominal counts of statfs(2) */
	struct kernel_ustat u;
	memset(&u, 0, sizeof(u));
	u.f_tfree  = vs.bfree > 0x7fffffffULL ? 0x7fffffff : (int32_t)vs.bfree;
	u.f_tinode = (unsigned long)vs.ffree;
	return copy_to_user(ubuf, &u, sizeof(u)) ? -EFAULT : 0;
}

/* sysfs(2): 1 name -> index, 2 index -> name, 3 count; the list is the one
 * /proc/filesystems prints (vfs_fstype_name order). */
static __attribute__((unused)) long sys_sysfs(int option, uint64_t a1, uint64_t a2)
{
	switch (option) {
	case 1: {
		char name[33];
		if (strncpy_from_user(name, (const void *)(uintptr_t)a1, sizeof(name)) < 0) return -EFAULT;
		name[32] = '\0';
		int i = vfs_fstype_index(name);
		return i < 0 ? -EINVAL : i;
	}
	case 2: {
		if (a1 > 0x7fffffffULL) return -EINVAL;
		const char *name = vfs_fstype_name((int)a1);
		if (!name) return -EINVAL;
		return copy_to_user((void *)(uintptr_t)a2, name, strlen(name) + 1) ? -EFAULT : 0;
	}
	case 3:
		return vfs_fstype_count();
	default:
		return -EINVAL;
	}
}

/* vhangup(2): needs CAP_SYS_TTY_CONFIG. Detaches the caller's controlling tty
 * from every process holding it (tty_hangup). A serial port is hung up whole:
 * its foreground group is told and files open on it are dead (a getty does this
 * to be alone on the line). For the others the SIGHUP/SIGCONT is not sent: that
 * pgrp lives in the tty driver, not reachable from here, so only the detach half
 * of a hangup is done. */
static __attribute__((unused)) long sys_vhangup(void)
{
	process_t *p = task_current();
	if (!capable_task(p, CAP_SYS_TTY_CONFIG)) return -EPERM;
	if (p->ctty && !serial_vhangup(p->ctty)) tty_hangup(p->ctty, 0);
	return 0;
}

/* ── capabilities (root always has all) ─────────────────── */

#define CAP_V1_ 0x19980330   /* one 32-bit set */
#define CAP_V2_ 0x20071026   /* two, as v3 */

/* The header, as Linux's cap_validate_magic: v1 has one data struct, v2 and v3
 * two; any other version is EINVAL with v3 written back (LTP capset02). *n is
 * the number of data structs. */
static long cap_header(void *hdrp, uint32_t *version, int32_t *pid, int *n)
{
	struct { uint32_t version; int32_t pid; } h;
	if (!hdrp || copy_from_user(&h, hdrp, sizeof h) != 0) return -EFAULT;
	*version = h.version;
	*pid = h.pid;
	if (h.version == CAP_V1_) { *n = 1; return 0; }
	if (h.version == CAP_V2_ || h.version == _LINUX_CAPABILITY_VERSION_3) { *n = 2; return 0; }
	uint32_t v3 = _LINUX_CAPABILITY_VERSION_3;
	if (copy_to_user(hdrp, &v3, 4) != 0) return -EFAULT;
	return -EINVAL;
}

/* capget, as Linux: another process's sets by pid (ESRCH), the version's
 * number of structs. With a bad version and no data pointer it is a probe:
 * the preferred version is written back and the answer is 0. */
static long sys_capget(void *hdrp, void *datap)
{
	uint32_t version; int32_t pid; int n;
	long r = cap_header(hdrp, &version, &pid, &n);
	if (r == -EINVAL && !datap) return 0;
	if (r) return r;
	if (!datap) return 0;
	process_t *p = task_current(), *t = p;
	if (pid < 0) return -EINVAL;
	if (pid && pid != (int32_t)p->pid) {
		t = proc_get_user(pid);
		if (!t) return -ESRCH;
	}
	uint32_t data[6] = {
		(uint32_t)t->cap_effective, (uint32_t)t->cap_permitted, (uint32_t)t->cap_inheritable,
		(uint32_t)(t->cap_effective >> 32), (uint32_t)(t->cap_permitted >> 32), (uint32_t)(t->cap_inheritable >> 32),
	};
	if (t != p) proc_put(t);
	return copy_to_user(datap, data, (size_t)n * 12) == 0 ? 0 : -EFAULT;
}

/* capset, as Linux's cap_capset: only the caller's own sets (another pid is
 * EPERM); permitted may only shrink, effective stays within it, and the new
 * inheritable set stays within the old inheritable and the bounding set, and
 * without CAP_SETPCAP within old inheritable and permitted. Ranix let root
 * skip the inheritable rule, took any version and any pid (LTP capset02-04). */
static long sys_capset(void *hdrp, const void *datap)
{
	uint32_t version; int32_t pid; int n;
	long r = cap_header(hdrp, &version, &pid, &n);
	if (r) return r;
	process_t *p = task_current();
	if (pid && pid != (int32_t)p->pid && pid != (int32_t)p->tgid) return -EPERM;
	uint32_t data[6] = { 0 };
	if (!datap || copy_from_user(data, datap, (size_t)n * 12) != 0) return -EFAULT;
	uint64_t new_eff  = (uint64_t)data[0] | ((uint64_t)data[3] << 32);
	uint64_t new_perm = (uint64_t)data[1] | ((uint64_t)data[4] << 32);
	uint64_t new_inh  = (uint64_t)data[2] | ((uint64_t)data[5] << 32);
	if (n == 1) {   /* v1 sets the low 32 and keeps the rest */
		new_eff  |= p->cap_effective   & ~0xffffffffULL;
		new_perm |= p->cap_permitted   & ~0xffffffffULL;
		new_inh  |= p->cap_inheritable & ~0xffffffffULL;
	}
	if (!(p->cap_effective & (1ULL << CAP_SETPCAP)) &&
	    (new_inh & ~(p->cap_inheritable | p->cap_permitted)) != 0)
		return -EPERM;
	if ((new_inh & ~(p->cap_inheritable | ~p->cap_bset_dropped)) != 0) return -EPERM;
	if ((new_perm & ~p->cap_permitted) != 0) return -EPERM;
	if ((new_eff & ~new_perm) != 0) return -EPERM;
	p->cap_permitted   = new_perm;
	p->cap_effective   = new_eff;
	p->cap_inheritable = new_inh;
	p->cap_ambient    &= new_perm & new_inh;   /* ambient never outlives P or I */
	return 0;
}

/* ── xattr — generic per-inode key/value store (vfs_inode_*xattr) ──
 * Namespaces follow Linux: only user./trusted./security./system. are valid;
 * who may read or change which is xattr_permission's. The path calls are one
 * function each, by a directory's descriptor and at flags: the plain calls give
 * AT_FDCWD and none, the l calls AT_SYMLINK_NOFOLLOW, the *at calls their own
 * (syscall_compat.c, with the calls that go by a descriptor). */
#define XATTR_NAME_MAX_LEN 255

/* An attribute name from the caller: empty or longer than 255 is ERANGE, as
 * Linux; it was cut quietly to 255 and the call went on (LTP setxattr01). */
static long xattr_name_in(char *kname, size_t sz, const char *uname)
{
	long n = strncpy_from_user(kname, uname, sz);
	if (n < 0) return -EFAULT;
	return n == 0 || (size_t)n >= sz ? -ERANGE : 0;
}
#define XATTR_VALUE_MAX    65536

static int xattr_ns(const char *name)
{
	if (!strncmp(name, "user.", 5))     return 1;
	if (!strncmp(name, "trusted.", 8))  return 2;
	if (!strncmp(name, "security.", 9)) return 2;
	/* system.* (POSIX ACLs): Ranix has no ACLs, so no filesystem takes them,
	 * as on Linux mounted noacl: EOPNOTSUPP for everyone. cp -p reads that
	 * as "no ACL" and uses chmod; the EPERM it got made apt-key, as _apt,
	 * fail to copy the archive keyrings, and apt update reject Debian. */
	return 0; /* unknown namespace → EOPNOTSUPP */
}

/* The inode a path names from dfd. at: with AT_SYMLINK_NOFOLLOW a final symlink
 * is the link itself, as on Linux; with AT_EMPTY_PATH the cwd is meant, and there
 * is no path. *own is set when the inode is a private copy the caller must free
 * (xattr_put). */
/* NULL with *own the walk's error (EFAULT, ENAMETOOLONG, ELOOP...: LTP
 * lgetxattr02 and listxattr02 got ENOENT for all of them) */
static vfs_inode_t *xattr_resolve(int dfd, const char *upath, int at, char *kpath, int *ro, int *own)
{
	*own = -ENOENT;
	int pr = (at & AT_EMPTY_PATH) ? resolve_cwd(kpath) : resolve_path(kpath, dfd, upath);
	if (pr) { *own = pr < 0 ? pr : -ENOENT; return NULL; }
	*own = 0;
	if (at & AT_SYMLINK_NOFOLLOW) {
		int r = 0;
		vfs_inode_t *in = vfs_lresolve(kpath, &r);
		if (in && ro) *ro = r;
		if (in && !in->cached) *own = 1;
		return in;
	}
	vfs_dentry_t *d = vfs_dentry_resolve(kpath);
	if (d && ro) *ro = vfs_dentry_readonly(d);
	return (d && d->inode) ? d->inode : NULL;
}

static void xattr_put(vfs_inode_t *in, int own) { if (own) vfs_inode_free(in); }

/* May the current task read (wr 0) or change (wr 1) the attribute name of in?
 * Linux xattr_permission, with the rules its capability module adds:
 *   - no change on an immutable or append-only inode (EPERM);
 *   - security.*: anyone reads; a change needs CAP_SETFCAP for
 *     security.capability, CAP_SYS_ADMIN for the rest (EPERM);
 *   - system.*: not here at all (no ACLs): EOPNOTSUPP, see xattr_ns;
 *   - trusted.*: CAP_SYS_ADMIN, without it a change is EPERM and a read finds
 *     nothing (ENODATA);
 *   - user.*: only on regular files and directories (elsewhere EPERM, ENODATA);
 *     in a sticky directory a change by the owner or CAP_FOWNER only; then the
 *     file's own read or write permission (EACCES). */
static int xattr_permission(vfs_inode_t *in, const char *name, int wr)
{
	process_t *cp = task_current();
	if (!xattr_ns(name)) return -EOPNOTSUPP;   /* system.*, unknown */
	if (wr && (IS_IMMUTABLE(in) || IS_APPEND(in))) return -EPERM;
	if (!strncmp(name, "security.", 9)) {
		int cap = !strcmp(name, "security.capability") ? CAP_SETFCAP : CAP_SYS_ADMIN;
		return !wr || !cp || capable_task(cp, cap) ? 0 : -EPERM;
	}
	if (!strncmp(name, "trusted.", 8))
		return !cp || capable_task(cp, CAP_SYS_ADMIN) ? 0 : wr ? -EPERM : -ENODATA;
	/* user.*: files, directories and, since Linux 7.1, sockets (a varlink
	 * service marks its socket file; systemd 262's userdb clients read
	 * user.userdb.* there to skip services that cannot know a name, and
	 * without them every early-boot lookup waited out its timeout on a
	 * service not started yet). FIFOs, devices and symlinks stay closed. */
	if (!S_ISREG(in->mode) && !S_ISDIR(in->mode) && !S_ISSOCK(in->mode)) return wr ? -EPERM : -ENODATA;
	if (wr && S_ISDIR(in->mode) && (in->mode & S_ISVTX) && !fs_owner_or_capable(in->uid, in->gid))
		return -EPERM;
	return vfs_may_open(in, wr ? O_WRONLY : O_RDONLY);
}

static long xattr_set(int dfd, const char *upath, int at, const char *uname, const void *uval,
                      size_t size, int flags)
{
	char kname[XATTR_NAME_MAX_LEN + 1]; PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	if (flags & ~(1 | 2)) return -EINVAL;   /* only XATTR_CREATE, XATTR_REPLACE; first, as Linux */
	{ long ne = xattr_name_in(kname, sizeof(kname), uname); if (ne) return ne; }
	if (!xattr_ns(kname)) return -EOPNOTSUPP;
	if (size > XATTR_VALUE_MAX) return -E2BIG;
	int ro = 0, own;
	vfs_inode_t *in = xattr_resolve(dfd, upath, at, kpath, &ro, &own);
	if (!in) return own ? own : -ENOENT;
	long r;
	void *kv = NULL;
	if (ro) { r = -EROFS; goto out; }
	if ((r = xattr_permission(in, kname, 1))) goto out;
	if (size) {
		kv = kmalloc(size);
		if (!kv) { r = -ENOMEM; goto out; }
		if (copy_from_user(kv, uval, size) != 0) { r = -EFAULT; goto out; }
	}
	vfs_iattr_t a = { .valid = ATTR_XATTR_SET, .xname = kname, .xval = kv, .xlen = size, .xflags = flags };
	r = vfs_inode_setattr(in, &a);
out:
	if (kv) kfree(kv);
	xattr_put(in, own);
	return r;
}

static long xattr_get_inode(vfs_inode_t *in, const char *kname, void *uval, size_t size)
{
	if (size == 0) return vfs_inode_getxattr(in, kname, NULL, 0);
	if (size > XATTR_VALUE_MAX) size = XATTR_VALUE_MAX;
	void *kv = kmalloc(size);
	if (!kv) return -ENOMEM;
	ssize_t r = vfs_inode_getxattr(in, kname, kv, size);
	if (r >= 0 && copy_to_user(uval, kv, (size_t)r) != 0) r = -14;
	kfree(kv);
	return r;
}

static long xattr_get(int dfd, const char *upath, int at, const char *uname, void *uval, size_t size)
{
	char kname[XATTR_NAME_MAX_LEN + 1]; PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	{ long ne = xattr_name_in(kname, sizeof(kname), uname); if (ne) return ne; }
	int own;
	vfs_inode_t *in = xattr_resolve(dfd, upath, at, kpath, NULL, &own);
	if (!in) return own ? own : -ENOENT;
	long r = xattr_permission(in, kname, 0);
	if (!r) r = xattr_get_inode(in, kname, uval, size);
	xattr_put(in, own);
	return r;
}

static long xattr_list(int dfd, const char *upath, int at, char *ulist, size_t size)
{
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int own;
	vfs_inode_t *in = xattr_resolve(dfd, upath, at, kpath, NULL, &own);
	if (!in) return own ? own : -ENOENT;
	long r;
	if (size == 0) { r = vfs_inode_listxattr(in, NULL, 0); goto out; }
	if (size > XATTR_VALUE_MAX) size = XATTR_VALUE_MAX;
	char *kl = kmalloc(size);
	if (!kl) { r = -ENOMEM; goto out; }
	r = vfs_inode_listxattr(in, kl, size);
	if (r >= 0 && copy_to_user(ulist, kl, (size_t)r) != 0) r = -14;
	kfree(kl);
out:
	xattr_put(in, own);
	return r;
}

static long sys_getxattr(const char *p, const char *n, void *v, size_t s) { return xattr_get(AT_FDCWD, p, 0, n, v, s); }
static long sys_lgetxattr(const char *p, const char *n, void *v, size_t s) { return xattr_get(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, n, v, s); }
static long sys_setxattr(const char *p, const char *n, const void *v, size_t s, int f) { return xattr_set(AT_FDCWD, p, 0, n, v, s, f); }
static long sys_lsetxattr(const char *p, const char *n, const void *v, size_t s, int f) { return xattr_set(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, n, v, s, f); }
static long sys_listxattr(const char *p, char *l, size_t s) { return xattr_list(AT_FDCWD, p, 0, l, s); }
static long sys_llistxattr(const char *p, char *l, size_t s) { return xattr_list(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, l, s); }

static long xattr_remove(int dfd, const char *p, int at, const char *n)
{
	char kname[XATTR_NAME_MAX_LEN + 1]; PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	{ long ne = xattr_name_in(kname, sizeof(kname), n); if (ne) return ne; }
	if (!xattr_ns(kname)) return -EOPNOTSUPP;
	int ro = 0, own;
	vfs_inode_t *in = xattr_resolve(dfd, p, at, kpath, &ro, &own);
	if (!in) return own ? own : -ENOENT;
	long r = ro ? -EROFS : xattr_permission(in, kname, 1);
	if (!r) {
		vfs_iattr_t a = { .valid = ATTR_XATTR_REMOVE, .xname = kname };
		r = vfs_inode_setattr(in, &a);
	}
	xattr_put(in, own);
	return r;
}

static long sys_removexattr(const char *p, const char *n) { return xattr_remove(AT_FDCWD, p, 0, n); }
static long sys_lremovexattr(const char *p, const char *n) { return xattr_remove(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, n); }

static long sys_fgetxattr(int fd, const char *n, void *v, size_t s)
{
	process_t *cp = task_current();
	vfs_file_t *f = (cp && cp->fds) ? fget(cp->fds, fd) : NULL;   /* held across the copies */
	if (!f || !f->inode) { if (f) fput(f); return -EBADF; }
	char kname[XATTR_NAME_MAX_LEN + 1];
	long r = xattr_name_in(kname, sizeof(kname), n);
	if (!r) r = xattr_permission(f->inode, kname, 0);
	if (!r) r = xattr_get_inode(f->inode, kname, v, s);
	fput(f);
	return r;
}

/* ── batch: missing syscalls ─────────────────────────────── */

static long pread_piece(int fd, void *buf, size_t count, off_t offset)
{
	if (!access_ok(buf, count)) return -EFAULT;
	return vfs_pread(fd, buf, count, offset);
}

static long pwrite_piece(int fd, const void *buf, size_t count, off_t offset)
{
	if (!access_ok(buf, count)) return -EFAULT;
	return vfs_pwrite(fd, buf, count, offset);
}

static long sys_pread64(int fd, void *buf, size_t count, off_t offset)
{
	return task_io_called(pread_piece(fd, buf, count, offset), 0);
}

static long sys_pwrite64(int fd, const void *buf, size_t count, off_t offset)
{
	return task_io_called(pwrite_piece(fd, buf, count, offset), 1);
}

/* mremap(MREMAP_MAYMOVE | MREMAP_FIXED): the range moves to new_addr, whatever
 * its size. It used to be taken only when growing and then ignored new_addr, and
 * a same-size move returned old_addr untouched: LTP mremap06 read another page's
 * data through it. A shared file mapping and the vDSO move as a VMA, their pages
 * come again by the same offset; anything else is copied into a mapping of the
 * same protection at new_addr. Linux: EINVAL without MAYMOVE, unaligned, overlap. */
static long mremap_fixed(process_t *p, uint64_t old_addr, size_t old_size, size_t new_size,
                         int flags, uint64_t new_addr)
{
	if (!(flags & 1) || (new_addr & (PAGE_SIZE - 1))) return -EINVAL;
	if (old_size == 0) return -EINVAL;
	if (!access_ok((void *)new_addr, new_size)) return -EINVAL;
	if (new_addr < old_addr + old_size && old_addr < new_addr + new_size) return -EINVAL;
	vm_space_t *vs = p->vm;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vs->vmas;
	while (v && !(old_addr >= v->vaddr && old_addr < v->vaddr + v->size)) v = v->next;
	int whole = v && old_addr + old_size <= v->vaddr + v->size;
	uint32_t vfl = v ? v->flags : 0;
	int by_vma = whole && ((vfl & VMA_VDSO) || (v->file && !(vfl & VMA_ANON) && (vfl & VMA_SHARED)));
	/* private anonymous memory: a page never touched is a zero page to come,
	 * at the new place as at the old, so only the pages there are copied
	 * (copying every one faulted in all of an untouched reservation) */
	int sparse = whole && !v->file && (vfl & VMA_ANON) && !(vfl & VMA_SHARED);
	spin_unlock_irq(&vs->fault_lock, f);
	if (!whole) return -EFAULT;
	if (munmap_locked(p, new_addr, new_size) < 0) return -ENOMEM;
	if (by_vma) {
		f = spin_lock_irq(&vs->fault_lock);
		v = vs->vmas;   /* again: the lock was dropped */
		while (v && !(old_addr >= v->vaddr && old_addr < v->vaddr + v->size)) v = v->next;
		vma_t *n = (v && (v->file || (v->flags & VMA_VDSO)) && old_addr + old_size <= v->vaddr + v->size)
		           ? vma_add_locked(vs, new_addr, new_size, v->flags) : NULL;
		if (n) {
			if (v->file) vma_file_attach(n, v->file);
			n->pgoff = v->pgoff + (old_addr - v->vaddr);
			if (vs->vdso >= old_addr && vs->vdso < old_addr + old_size) vs->vdso += new_addr - old_addr;   /* the image */
		}
		spin_unlock_irq(&vs->fault_lock, f);
		if (!n) return -ENOMEM;
		munmap_locked(p, old_addr, old_size);
		return (long)new_addr;
	}
	int prot = (vfl & VMA_READ ? PROT_READ : 0) | (vfl & VMA_WRITE ? PROT_WRITE : 0) |
	           (vfl & VMA_EXEC ? PROT_EXEC : 0);
	long na = mmap_generic(new_addr, new_size, PROT_READ | PROT_WRITE,
	                       MAP_ANONYMOUS | ((vfl & VMA_SHARED) ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, -1, 0);
	if (na < 0) return na;
	char *b = kmalloc(PAGE_SIZE);
	if (!b) { munmap_locked(p, new_addr, new_size); return -ENOMEM; }
	long r = na;
	size_t n = old_size < new_size ? old_size : new_size;
	for (size_t off = 0; off < n && r == na; off += PAGE_SIZE) {
		if (sparse && !arch_vm_get_paddr(vs->root, old_addr + off) && !swap_pte_at(vs, old_addr + off))
			continue;
		if (copy_from_user(b, (const void *)(old_addr + off), PAGE_SIZE) != 0) r = -EFAULT;
		else if (copy_to_user((void *)(new_addr + off), b, PAGE_SIZE) != 0) r = -ENOMEM;
	}
	kfree(b);
	/* the copy gets the old protection back before the old goes: a copy that
	 * stayed writable would widen what the caller mapped */
	if (r == na && prot != (PROT_READ | PROT_WRITE) && sys_mprotect(new_addr, new_size, prot) < 0) r = -ENOMEM;
	if (r != na) { munmap_locked(p, new_addr, new_size); return r; }
	munmap_locked(p, old_addr, old_size);
	return (long)new_addr;
}

static int mmap_over_rlimit(process_t *p, size_t len);
static long mremap_grow_copy(process_t *p, uint64_t old_addr, size_t old_size, size_t new_size, uint32_t vf);

/* mremap without MREMAP_MAYMOVE of a file mapping, the range after it free:
 * the VMA itself grows, its new pages the file's next ones, faulted in as any
 * (Linux vma_expand). The file mapping said ENOMEM (LTP mmap16: a one-block
 * shared mapping grown to two pages). Only the VMA's own end grows. */
static long mremap_grow_file(process_t *p, uint64_t old_addr, size_t old_size, size_t new_size)
{
	if (mmap_over_rlimit(p, new_size - old_size)) return -ENOMEM;
	vm_space_t *vs = p->vm;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_find_locked(vs, old_addr);
	long r = -ENOMEM;
	if (v && v->file && v->vaddr + v->size == old_addr + old_size) {
		vma_t *n = vma_first_after_locked(vs, old_addr + old_size);   /* the range must still be free */
		if (!n || n->vaddr >= old_addr + new_size) {
			v->size += new_size - old_size;
			vs->mapped += new_size - old_size;
			r = (long)old_addr;
		}
	}
	spin_unlock_irq(&vs->fault_lock, f);
	return r;
}

static long mremap_locked(uint64_t old_addr, size_t old_size, size_t new_size,
                          int flags, uint64_t new_addr)
{
	process_t *p = task_current();
	/* As Linux's mremap: the flags it knows and an aligned old_addr; then both
	 * sizes page-rounded before anything is judged by them, so a size that
	 * wraps to 0 is EINVAL (as a zero one: Linux's shared-memory duplicate is
	 * not done here), as is an old range past the user range (Linux's munmap
	 * of it); a new size past it is EINVAL for a fixed move and ENOMEM
	 * otherwise (no room) */
	if ((flags & ~3) || (old_addr & (PAGE_SIZE - 1))) return -EINVAL;
	old_size = (old_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	new_size = (new_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	if (!new_size || !old_size || !access_ok((void *)old_addr, old_size)) return -EINVAL;
	if (new_size > ARCH_USER_VA_END) return (flags & 2) ? -EINVAL : -ENOMEM;
	/* MREMAP_FIXED below vm.mmap_min_addr, as mmap (moving there is not done yet) */
	if ((flags & 2) && new_addr < MMAP_MIN_ADDR && !capable_task(p, CAP_SYS_RAWIO)) return -EPERM;
	/* As Linux's vma_to_resize, on every path: nothing mapped at old_addr, or
	 * an old range running past its mapping, is EFAULT. The moving paths said
	 * EINVAL (LTP mremap03: one PROT_NONE page, an old size of several). The
	 * heap has no VMA here, so a page there counts as mapped. */
	{
		/* the mappings are read under fault_lock: a sibling's munmap frees them */
		uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
		vma_t *v = vma_find_locked(p->vm, old_addr);
		int have = v != NULL, gap = 0, fixed = v && (v->flags & VMA_VDSO) && new_size > old_size;   /* no more of it to show */
		/* Linux merges neighbouring anonymous mappings into one; Ranix keeps
		 * them apart (a grow in place adds one), so the old range may run on
		 * through mappings that touch: only a gap in it is EFAULT. */
		for (uint64_t at = v ? v->vaddr + v->size : 0; v && at < old_addr + old_size; ) {
			vma_t *n = vma_find_locked(p->vm, at);
			if (!n || n->vaddr != at) { gap = 1; break; }
			at = n->vaddr + n->size;
		}
		spin_unlock_irq(&p->vm->fault_lock, lf);
		if (!have && !arch_vm_get_paddr(p->vm->root, old_addr) && !swap_pte_at(p->vm, old_addr)) return -EFAULT;
		if (gap || fixed) return -EFAULT;
	}
	/* a sealed mapping (mseal) neither moves, shrinks nor grows, and a move
	 * cannot land on one */
	if (vma_range_sealed(p->vm, old_addr, old_addr + old_size)) return -EPERM;
	if ((flags & 2) && vma_range_sealed(p->vm, new_addr, new_addr + new_size)) return -EPERM;
	if (flags & 2) return mremap_fixed(p, old_addr, old_size, new_size, flags, new_addr);
	if (new_size == old_size) return (long)old_addr;
	if (new_size < old_size) {
		munmap_locked(p, old_addr + new_size, old_size - new_size);
		return (long)old_addr;
	}
	/* Without MREMAP_MAYMOVE the mapping stays where it is. musl walks down the
	 * main stack this way, reading ENOMEM as "mapped" and EFAULT as "the end". */
	if (!(flags & 1)) {
		/* the probe below walks page by page and cannot be interrupted */
		if (new_size - old_size > (1UL << 30)) return -ENOMEM;
		/* what is needed of the mapping, copied out under fault_lock; a mapping
		 * anywhere in the range it would grow into is ENOMEM */
		uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
		vma_t *v = vma_find_locked(p->vm, old_addr);
		int have = v != NULL, vfile = v && v->file;
		uint32_t vfl = v ? v->flags : 0;
		uint64_t vend = v ? v->vaddr + v->size : 0;
		vma_t *nx = vma_first_after_locked(p->vm, old_addr + old_size);
		int taken = nx && nx->vaddr < old_addr + new_size;
		spin_unlock_irq(&p->vm->fault_lock, lf);
		if (!have && !arch_vm_get_paddr(p->vm->root, old_addr) && !swap_pte_at(p->vm, old_addr)) return -EFAULT;
		if (taken) return -ENOMEM;
		for (uint64_t a = old_addr + old_size; a < old_addr + new_size; a += PAGE_SIZE)
			if (arch_vm_get_paddr(p->vm->root, a) || swap_pte_at(p->vm, a)) return -ENOMEM;
		if (vfile && !(vfl & VMA_ANON)) return mremap_grow_file(p, old_addr, old_size, new_size);
		if (have && !vfile && (vfl & VMA_SHARED) && !(vfl & VMA_ANON) &&
		    vend == old_addr + old_size)
			return mremap_grow_copy(p, old_addr, old_size, new_size, vfl);
		if (!have || !(vfl & VMA_ANON) || (vfl & VMA_SHARED)) return -ENOMEM;
		int prot = (vfl & VMA_READ ? PROT_READ : 0) | (vfl & VMA_WRITE ? PROT_WRITE : 0) |
		           (vfl & VMA_EXEC ? PROT_EXEC : 0);
		long r = mmap_generic(old_addr + old_size, new_size - old_size, prot,
		                      MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
		return r < 0 ? r : (long)old_addr;
	}
	/* growing, may move: a free range of the new size, then moved there as
	 * MREMAP_FIXED does, so a shared file mapping stays the file's (LTP mremap01:
	 * a copy into anonymous memory never reached the file) and the protection
	 * stays what it was */
	long na = mmap_generic(0, new_size, 0 /* PROT_NONE */, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (na < 0) return -ENOMEM;
	long r = mremap_fixed(p, old_addr, old_size, new_size, 3, (uint64_t)na);
	if (r < 0) munmap_locked(p, (uint64_t)na, new_size);
	return r;
}

static long sys_mremap(uint64_t old_addr, size_t old_size, size_t new_size,
                       int flags, uint64_t new_addr)
{
	vm_space_t *vs = task_current()->vm;
	if (mutex_lock_killable(&vs->map_lock)) return -EINTR;
	long r = mremap_locked(old_addr, old_size, new_size, flags, new_addr);
	mutex_unlock(&vs->map_lock);
	return r;
}

static long sys_pause(void)
{
	process_t *p = task_current();
	while (!(p->sig_pending & ~p->sig_mask))
		task_sleep_if(!(p->sig_pending & ~p->sig_mask));
	return -EINTR;
}

static long sys_alarm(unsigned int seconds)
{
	process_t *p = task_current();
	/* read-and-replace under sched_lock so it can't race sched_tick's decrement
	 * (a nested tick on aarch64, or a cross-CPU tick) and report/leave a torn value. */
	uint64_t sf = spin_lock_irq(&sched_lock);
	uint64_t left = itimer_real_left_ns(p);
	unsigned int remaining = (unsigned int)(left / 1000000000ULL);
	/* Linux alarm_setitimer (do_getitimer's it_value): round to the nearest
	 * second, but never report 0 while time remains */
	uint64_t usec = (left % 1000000000ULL) / 1000;
	if ((!remaining && usec) || usec >= 500000) remaining++;
	itimer_real_set(p, (uint64_t)seconds * TIMER_HZ, 0);
	spin_unlock_irq(&sched_lock, sf);
	return (long)remaining;
}

static long sys_socketpair(int domain, int type, int protocol, int *sv)
{
    int sflags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    type &= SOCK_TYPE_MASK;
    /* An INET pair goes through socket()'s checks, then has no pair to make:
     * EINVAL type, EPROTONOSUPPORT protocol, EPERM raw, else EOPNOTSUPP, as
     * Linux (LTP socketpair01 got EAFNOSUPPORT for all) */
    if (domain == AF_INET || domain == AF_INET6) {
        if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW) return -EINVAL;
        if (!inet_proto_ok(domain, type, protocol)) return -EPROTONOSUPPORT;
        if (type == SOCK_RAW && !net_cap_ok(CAP_NET_RAW)) return -EPERM;
        return -EOPNOTSUPP;
    }
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if (protocol != 0 && protocol != AF_UNIX) return -EPROTONOSUPPORT;
    int seqpacket = type == 5;
    if (type == 5 /* SOCK_SEQPACKET */) type = SOCK_DGRAM;   /* a pair keeps its boundaries */
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return -EINVAL;

    socket_t *s0 = sock_alloc(AF_UNIX, type, 0);
    socket_t *s1 = sock_alloc(AF_UNIX, type, 0);
    if (!s0 || !s1 || sock_own(s0) || sock_own(s1)) { sock_free(s0); sock_free(s1); return -ENOMEM; }

    unix_link(s0, s1);   /* both new: never refused */
    /* SO_PEERCRED: both ends belong to the caller */
    unix_cred_take(&s0->pc);
    unix_cred_take(&s1->pc);
    s0->pc_set = s1->pc_set = 1;
    s0->unix_seqpacket = s1->unix_seqpacket = (uint8_t)seqpacket;
    s0->tcp_state = TCP_ESTABLISHED;
    s1->tcp_state = TCP_ESTABLISHED;

    int fd0 = sock_to_fd(s0, sflags);
    if (fd0 < 0) { unix_close(s0); unix_close(s1); return fd0; }
    int fd1 = sock_to_fd(s1, sflags);
    if (fd1 < 0) { unix_close(s1); vfs_close(fd0); return fd1; }   /* both or none */

    int kbuf[2] = { fd0, fd1 };
    if (copy_to_user(sv, kbuf, sizeof(kbuf)) != 0) {
        vfs_close(fd0);
        vfs_close(fd1);
        return -EFAULT;
    }
    return 0;
}

static long sys_flock(int fd, int operation)
{
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
	process_t *p = task_current();
	vfs_file_t *f = (p && p->fds) ? fget(p->fds, fd) : NULL;  /* pin across the wait loop */
	if (!f) return -EBADF;
	int cmd = operation & ~LOCK_NB;
	if (cmd == LOCK_UN) { vfs_flock_release(f); fput(f); return 0; }
	if (cmd != LOCK_SH && cmd != LOCK_EX) { fput(f); return -EINVAL; } /* EINVAL */
	for (;;) {
		int r = vfs_flock_try(f, cmd);
		if (r == 0) { fput(f); return 0; }
		if (operation & LOCK_NB) { fput(f); return -EAGAIN; } /* EWOULDBLOCK */
		yield();                              /* block: retry when holder releases */
		if (task_has_actionable_signal()) { fput(f); return -EINTR; } /* EINTR */
	}
}

static long sys_fsync(int fd)
{
	process_t *p = task_current();
	vfs_file_t *f = (p && p->fds) ? fd_get(p->fds, fd) : NULL;
	if (!f) return -EBADF;
	return vfs_fsync_inode(f->inode);
}
static long sys_fdatasync(int fd) { return sys_fsync(fd); }

/* sync_file_range(fd, offset, nbytes, flags): write back a byte range. Ranix
 * writes back the whole file, as fsync does. Its checks are Linux's: flags
 * beyond WAIT_BEFORE|WRITE|WAIT_AFTER (7), a negative offset or length, or an
 * end that wraps are EINVAL; a file that is not regular, a directory, a block
 * device or a symlink is ESPIPE (a pipe, a socket); a bad fd EBADF. It took
 * anything an fd went with (LTP sync_file_range01). */
static long sys_sync_file_range(int fd, off_t offset, off_t nbytes, unsigned int flags)
{
	if (flags & ~7u) return -EINVAL;
	if (offset < 0 || nbytes < 0 || (uint64_t)offset + (uint64_t)nbytes > 0x7fffffffffffffffULL) return -EINVAL;
	process_t *p = task_current();
	vfs_file_t *f = (p && p->fds) ? fd_get(p->fds, fd) : NULL;
	if (!f) return -EBADF;
	mode_t m = f->inode->mode;
	if (!S_ISREG(m) && !S_ISDIR(m) && !S_ISBLK(m) && !S_ISLNK(m)) return -ESPIPE;
	if (!flags) return 0;   /* nothing asked for */
	return S_ISLNK(m) ? 0 : vfs_fsync_inode(f->inode);
}

static long sys_fchdir(int fd)
{
	process_t *p = task_current();
	if (!p->fds) return -EBADF;
	vfs_file_t *f = fd_get_raw(p->fds, fd);
	if (!f) return -EBADF;
	if (!f->inode || (f->inode->mode & 0xF000) != 0x4000) return -ENOTDIR;
	if (vfs_may_enter(f->inode)) return -EACCES;   /* as chdir() */
	const char *fp = f->lpath ? f->lpath : f->path;   /* lpath: too long for path[] */
	if (fp[0] != '/') return -ENOTDIR;
	return fs_set_cwd(p->fs, fp);
}

static long sys_creat(const char *path, mode_t mode)
{
	return sys_open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);   /* the ABI's values (asm/fcntl.h) */
}

static long sys_lchown(const char *path, uid_t uid, gid_t gid)
{
	if (uid_from_user(&uid) || gid_from_user(&gid)) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, AT_FDCWD, path);
	if (r) return r;
	return vfs_lchown(kp, uid, gid);
}

static long sys_getrusage(int who, void *usage)
{
	if (!usage) return -EFAULT;
	process_t *p = task_current();
	if (who != 0 && who != -1 && who != 1) return -EINVAL;
	/* SELF: the whole process, every live thread and the leader's record of
	 * ended ones; THREAD: the caller; CHILDREN: the reaped child processes.
	 * The counters: ru_maxrss (KB), ru_minflt, ru_majflt, ru_nvcsw, ru_nivcsw. */
	uint64_t ut, st, mf, jf, vc, ic, rss;
	task_io_t io;   /* ru_inblock, ru_oublock: 512-byte units of read_bytes and write_bytes */
	if (who == -1) {
		ut = p->cutime_ticks; st = p->cstime_ticks;
		mf = p->cmin_flt; jf = p->cmaj_flt; vc = p->cnvcsw; ic = p->cnivcsw; rss = p->cmaxrss_kb;
		io = p->cio;
	} else {
		uint64_t c[7];
		proc_rusage_counts(p, who == 1, c, &io);
		mf = c[0]; jf = c[1]; vc = c[2]; ic = c[3]; rss = c[4]; ut = c[5]; st = c[6];
		if (p->vm && (uint64_t)p->vm->rss_hiwater / 1024 > rss) rss = (uint64_t)p->vm->rss_hiwater / 1024;
	}
	int64_t r[18];   /* struct rusage = 18 longs (144 bytes) */
	memset(r, 0, sizeof(r));
	uint64_t hz = TIMER_HZ;
	r[0] = (int64_t)(ut / hz);                       /* ru_utime.tv_sec  */
	r[1] = (int64_t)((ut % hz) * (1000000 / hz));    /* ru_utime.tv_usec */
	r[2] = (int64_t)(st / hz);                       /* ru_stime.tv_sec  */
	r[3] = (int64_t)((st % hz) * (1000000 / hz));    /* ru_stime.tv_usec */
	r[4]  = (int64_t)rss;
	r[8]  = (int64_t)mf;   /* ru_minflt: after ixrss, idrss, isrss */
	r[9]  = (int64_t)jf;
	r[11] = (int64_t)(io.read_bytes / 512);    /* after nswap */
	r[12] = (int64_t)(io.write_bytes / 512);
	r[16] = (int64_t)vc;   /* after msgsnd, msgrcv, nsignals */
	r[17] = (int64_t)ic;
	if (copy_to_user(usage, r, sizeof(r)) != 0) return -EFAULT;
	return 0;
}

/* Linux setreuid: the real uid may become the real or effective uid, the
 * effective uid any of the three; other ids take CAP_SETUID. The saved uid
 * follows the new effective uid when the real uid is set, or when the effective
 * uid is set to something other than the old REAL uid. So setreuid(-1, ruid) is
 * a temporary drop that setreuid(-1, saved) undoes. */
static long sys_setreuid(uid_t ruid, uid_t euid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	uid_t old_r = p->uid, old_euid = p->euid;
	int was_priv = cred_has_root(p);
	if (uid_from_user(&ruid) || uid_from_user(&euid)) return -EINVAL;
	uid_t new_r = (ruid != (uid_t)-1) ? ruid : p->uid;
	uid_t new_e = (euid != (uid_t)-1) ? euid : p->euid;
	if (ruid != (uid_t)-1 && ruid != p->uid && ruid != p->euid &&
	    !capable_setid((struct process *)p, CAP_SETUID, ruid))
		return -EPERM;
	if (euid != (uid_t)-1 && !may_take_uid(p, euid)) return -EPERM;
	p->uid  = new_r;
	p->euid = new_e;
	cred_nproc_charge(p, old_r);
	if (ruid != (uid_t)-1 || (euid != (uid_t)-1 && euid != old_r))
		p->suid = new_e;
	p->fs_uid_set = 0;   /* the fsuid follows the euid again */
	cred_setxuid_fixup(p, was_priv, old_euid);
	setid_dumpable(p, old);
	return 0;
}

/* the same rules for gids (Linux setregid) */
static long sys_setregid(gid_t rgid, gid_t egid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	gid_t old_r = p->gid;
	if (gid_from_user(&rgid) || gid_from_user(&egid)) return -EINVAL;
	gid_t new_r = (rgid != (gid_t)-1) ? rgid : p->gid;
	gid_t new_e = (egid != (gid_t)-1) ? egid : p->egid;
	if (rgid != (gid_t)-1 && rgid != p->gid && rgid != p->egid &&
	    !capable_setid((struct process *)p, CAP_SETGID, rgid))
		return -EPERM;
	if (egid != (gid_t)-1 && !may_take_gid(p, egid)) return -EPERM;
	p->gid  = new_r;
	p->egid = new_e;
	if (rgid != (gid_t)-1 || (egid != (gid_t)-1 && egid != old_r))
		p->sgid = new_e;
	p->fs_gid_set = 0;
	setid_dumpable(p, old);
	return 0;
}

static long sys_setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	uid_t old_euid = p->euid;
	int was_priv = cred_has_root(p);
	if (uid_from_user(&ruid) || uid_from_user(&euid) || uid_from_user(&suid)) return -EINVAL;
	uid_t new_r = (ruid != (uid_t)-1) ? ruid : p->uid;
	uid_t new_e = (euid != (uid_t)-1) ? euid : p->euid;
	uid_t new_s = (suid != (uid_t)-1) ? suid : p->suid;
	if (!may_take_uid(p, new_r) || !may_take_uid(p, new_e) || !may_take_uid(p, new_s))
		return -EPERM;
	uid_t old_ruid = p->uid;
	p->uid = new_r; p->euid = new_e; p->suid = new_s;
	cred_nproc_charge(p, old_ruid);
	p->fs_uid_set = 0;
	cred_setxuid_fixup(p, was_priv, old_euid);
	setid_dumpable(p, old);
	return 0;
}

static long sys_getresuid(uid_t *ruid, uid_t *euid, uid_t *suid)
{
	process_t *p = task_current();
	user_namespace_t *ns = current_user_ns();
	uid_t r = from_kuid(ns, p->uid), e = from_kuid(ns, p->euid), s = from_kuid(ns, p->suid);
	if (copy_to_user(ruid, &r, sizeof(uid_t))) return -EFAULT;
	if (copy_to_user(euid, &e, sizeof(uid_t))) return -EFAULT;
	if (copy_to_user(suid, &s, sizeof(uid_t))) return -EFAULT;
	return 0;
}

static long sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	if (gid_from_user(&rgid) || gid_from_user(&egid) || gid_from_user(&sgid)) return -EINVAL;
	gid_t new_r = (rgid != (gid_t)-1) ? rgid : p->gid;
	gid_t new_e = (egid != (gid_t)-1) ? egid : p->egid;
	gid_t new_s = (sgid != (gid_t)-1) ? sgid : p->sgid;
	if (!may_take_gid(p, new_r) || !may_take_gid(p, new_e) || !may_take_gid(p, new_s))
		return -EPERM;
	p->gid = new_r; p->egid = new_e; p->sgid = new_s;
	p->fs_gid_set = 0;
	setid_dumpable(p, old);
	return 0;
}

static long sys_getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid)
{
	process_t *p = task_current();
	user_namespace_t *ns = current_user_ns();
	gid_t r = from_kgid(ns, p->gid), e = from_kgid(ns, p->egid), s = from_kgid(ns, p->sgid);
	if (copy_to_user(rgid, &r, sizeof(gid_t))) return -EFAULT;
	if (copy_to_user(egid, &e, sizeof(gid_t))) return -EFAULT;
	if (copy_to_user(sgid, &s, sizeof(gid_t))) return -EFAULT;
	return 0;
}

/* fsuid/fsgid: the ids file access is checked for (kernel/fscred.c). A task
 * may set them to one of its real, effective, saved or current fs ids; any
 * other takes CAP_SETUID / CAP_SETGID. An invalid id (-1) changes nothing.
 * Returns the previous value either way, as Linux; the fsuid is the euid until
 * set, and again after any set*uid. */
static long sys_setfsuid(uid_t fsuid)
{
	process_t *p = task_current();
	uid_t prev = task_fsuid(p);
	long shown = (long)from_kuid(current_user_ns(), prev);   /* the previous one, as the caller names it */
	if (fsuid == (uid_t)-1 || uid_from_user(&fsuid)) return shown;
	if (fsuid == prev || may_take_uid(p, fsuid)) {
		setid_old_t old = setid_save(p);
		p->fsuid = fsuid;
		p->fs_uid_set = 1;
		cred_fsuid_fixup(p, prev);
		setid_dumpable(p, old);
	}
	return shown;
}

static long sys_setfsgid(gid_t fsgid)
{
	process_t *p = task_current();
	gid_t prev = task_fsgid(p);
	long shown = (long)from_kgid(current_user_ns(), prev);
	if (fsgid == (gid_t)-1 || gid_from_user(&fsgid)) return shown;
	if (fsgid == prev || may_take_gid(p, fsgid)) {
		setid_old_t old = setid_save(p);
		p->fsgid = fsgid;
		p->fs_gid_set = 1;
		setid_dumpable(p, old);
	}
	return shown;
}

#define PER_LINUX        0x0000
#define ADDR_NO_RANDOMIZE 0x0040000
#define PER_MASK         0x00ffffff
/* personality(2): a process can read its current execution domain by passing
 * 0xffffffff, or set a new one. Only ADDR_NO_RANDOMIZE has a cheap effect here
 * (it disables ASLR for the next exec); the rest is stored and echoed back. */
static long sys_personality(unsigned int persona)
{
	process_t *p = task_current();
	uint32_t old = p->personality;
	if (persona != 0xffffffffu)
		p->personality = persona;
	return (long)old;
}

/* getcpu(2): which CPU the caller is running on, and its NUMA node (always 0). */
static long sys_getcpu(unsigned int *cpu, unsigned int *node, void *tcache)
{
	(void)tcache;
	unsigned int c = (unsigned int)arch_get_cpu_ctx()->cpu_id;
	unsigned int n = 0;
	if (cpu  && copy_to_user(cpu,  &c, sizeof(c))) return -EFAULT;
	if (node && copy_to_user(node, &n, sizeof(n))) return -EFAULT;
	return 0;
}

/* Linux: up to sizeof(sigset_t), that many bytes written */
static long sys_rt_sigpending(uint64_t *uset, size_t sigsetsize)
{
	if (sigsetsize > ARCH_SIGSET_BYTES) return -EINVAL;
	if (!access_ok(uset, sigsetsize)) return -EFAULT;
	uint64_t pending = task_current()->sig_pending;
	return sigset_to_user_n(uset, pending, sigsetsize) == 0 ? 0 : -14;
}

static long sys_rt_sigsuspend(const uint64_t *unewmask, size_t sigsetsize)
{
	if (!sigset_size_ok(sigsetsize)) return -EINVAL;   /* as Linux */
	uint64_t newmask;
	if (sigset_from_user(&newmask, unewmask) != 0) return -EFAULT;
	process_t *p = task_current();
	p->sig_saved_mask = p->sig_mask;
	p->sig_mask = newmask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	p->sig_mask_saved = 1;   /* the handler must run under newmask */
	while (!(p->sig_pending & ~p->sig_mask))
		task_sleep_if(!(p->sig_pending & ~p->sig_mask));
	return -EINTR;
}

/* kp is a resolved kernel-absolute path. dev = major:minor for char/block. */
static long do_mknod(const char *kp, mode_t mode, uint64_t dev)
{
	int type = mode & 0xF000;
	if (type == 0x1000 /* S_IFIFO */) return vfs_mkfifo(kp, mode);
	/* the umask applies to every node, as Linux; a socket node needs no CAP_MKNOD
	 * (vfs_mknod) and was refused with EINVAL (LTP mknod07 wants EACCES, EROFS) */
	mode_t perm = mode & 07777 & ~fs_umask_of(task_current());
	if (type == 0x2000 /* S_IFCHR */ || type == 0x6000 /* S_IFBLK */)
		return vfs_mknod(kp, (mode_t)type | perm, (dev_t)dev);
	if (type == 0xC000 /* S_IFSOCK */) return vfs_mknod(kp, (mode_t)type | perm, 0);
	if (type == 0 || type == 0x8000 /* S_IFREG */) return vfs_mkreg(kp, mode & 07777);
	return -EINVAL; /* not a node type */
}

static long sys_mknod(const char *path, mode_t mode, uint64_t dev)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, -100 /*AT_FDCWD*/, path);
	if (r) return r;
	return do_mknod(kp, mode, dev);
}

static long sys_mknodat(int dirfd, const char *path, mode_t mode, uint64_t dev)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, dirfd, path);
	if (r) return r;
	return do_mknod(kp, mode, dev);
}

/* acct(2): name a file to append a record to for every process that ends in
 * the caller's pid namespace (kernel/acct.c), or NULL to stop. As Linux:
 * CAP_SYS_PACCT, else EPERM; the file is opened for appending, so the open's
 * own errors come back (ENOENT, EACCES, EISDIR, EROFS); one that is no
 * regular file is EACCES. A new file replaces the one before. */
#define CAP_SYS_PACCT_ 20
static long sys_acct(const char *upath)
{
	process_t *p = task_current();
	if (!capable_task(p, CAP_SYS_PACCT_)) return -EPERM;
	if (!upath) { acct_set(p, NULL); return 0; }
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	long r = resolve_path(kp, -100 /* AT_FDCWD */, upath);
	if (r) return r;
	long fd = vfs_open(kp, O_WRONLY | O_APPEND, 0);
	if (fd == -1 || fd == -2) return -ENOENT;
	if (fd < 0) return fd;
	vfs_file_t *f = fd_remove(p->fds, (int)fd);
	if (!f) return -EBADF;
	if (!S_ISREG(f->inode->mode)) { fput(f); return -EACCES; }
	acct_set(p, f);
	return 0;
}

static long sys_sync(void)
{
#if IS_ENABLED(CONFIG_FS_EXT2)
	ext2_sync_all();
#endif
	block_flush_all();
	return 0;
}

/* ktarget and ksrc: PATH_MAX each, from sys_mount's allocation. On the stack
 * they made this the largest frame in the kernel (8.3 KB of a 16 KB stack); a
 * disk mount runs deep (ext2 log start, NVMe read) and a timer interrupt on top
 * ran the stack off its end (c-umountbusy, 11-26). */
/* Linux path_mount looks the mount point up first: nothing there is ENOENT
 * whatever else is wrong with the call (LTP mount02) */
static vfs_dentry_t *mount_point_lookup(const char *ktarget)
{
	vfs_dentry_t *d = vfs_dentry_resolve(ktarget);
	return d && d->inode ? d : NULL;
}

/* mount(2)'s data as an option string, up to a page with its NUL (Linux takes
 * no more), into kopts of that size. 1: it is there, 0: none given, -errno:
 * not readable, or longer. */
#define MOUNT_OPTS_MAX PAGE_SIZE
static long mount_opts_in(const void *data, char *kopts)
{
	if (!data) return 0;
	long n = strncpy_from_user(kopts, data, MOUNT_OPTS_MAX);
	if (n < 0) return -EFAULT;
	return n < (long)MOUNT_OPTS_MAX ? 1 : -EINVAL;
}

/* The tree a bind or a move is of. None named, or "", is EINVAL, not a path
 * that is not there. */
static int mount_source_path(const char *source, char *ksrc)
{
	char c;
	if (!source) return -EINVAL;
	if (copy_from_user(&c, source, 1)) return -EFAULT;
	return c ? resolve_path(ksrc, AT_FDCWD, source) : -EINVAL;
}

/* mount(2) of a disk filesystem: source names the block device ("/dev/usb0"),
 * which becomes the fill data, and what /proc/mounts shows as the source */
static long mount_block_fs(const char *source, const char *ktarget, const char *fsname,
                           unsigned long mflags, const char *opts, vfs_dentry_t *mpd)
{
	char ksrc[256];
	if (!source) return -EINVAL;   /* no source given (Linux: EINVAL); a bad pointer is EFAULT */
	if (strncpy_from_user(ksrc, source, sizeof(ksrc)) < 0) return -EFAULT;
	const char *name = ksrc;
	for (const char *p = ksrc; *p; p++)
		if (*p == '/') name = p + 1;
	block_device_t *bd = block_device_find(name);
	if (bd && bd->kernel_only) bd = NULL;
	if (!bd) {
		/* why not, as Linux's lookup_bdev says it: no such path (ENOENT),
		 * not a block device (ENOTBLK), a device with no driver here
		 * (ENXIO). It said ENODEV, which means "no such filesystem type":
		 * LTP probes a type by mounting /dev/zero and took ext2, ext4,
		 * vfat, exfat and ntfs for missing, skipping every test on them. */
		vfs_stat_t st;
		PATHBUF(abs);   /* a relative source is from the cwd (it said ENOENT for one) */
		if (!abs) return -ENOMEM;
		int ar = resolve_path(abs, AT_FDCWD, source);
		if (ar) return ar;
		if (vfs_stat(abs, &st) != 0) return -ENOENT;
		return S_ISBLK(st.mode) ? -ENXIO : -ENOTBLK;
	}
	/* Linux mount_bdev/get_tree_bdev: a read-write mount of a device set
	 * read-only (BLKROSET) is EACCES. Ranix's own protection keeps mounting
	 * the disk read-only instead. */
	if (bd->ro_user && !(mflags & MS_RDONLY)) return -EACCES;
	/* -o offset=BYTES: a filesystem further into the device, as losetup -o
	 * would give. A device of its own, so the bytes before it stay out of reach. */
	if (opts && strncmp(opts, "offset=", 7) == 0) {
		static int slices;
		uint64_t off = 0;
		for (const char *p = opts + 7; *p >= '0' && *p <= '9'; p++) off = off * 10 + (uint64_t)(*p - '0');
		uint64_t lba = off / BLOCK_SIZE;
		if (!off || (off % BLOCK_SIZE) || lba >= bd->size_blocks || slices >= 99) return -EINVAL;
		bd = block_partition_add(bd, lba, bd->size_blocks - lba, BLOCK_SLICE_NO + ++slices, NULL);
		if (!bd) return -ENOMEM;
	}
	/* Linux do_add_mount: a directory root needs a directory mount point */
	if (!S_ISDIR(mpd->inode->mode)) return -ENOTDIR;
	/* ... and the same filesystem on the same mount point is EBUSY */
	if (vfs_mounted_here(ktarget, bd)) return -EBUSY;
	return vfs_mount_src(ktarget, fsname, bd, mflags, ksrc);
}

/* opts: mount(2)'s data (mount_opts_in), NULL without any */
static long sys_mount_in(const char *source, const char *target, const char *fstype,
                         unsigned long flags, const char *opts, char *ktarget, char *ksrc)
{
	char kfstype[64];
	int tr = resolve_path(ktarget, AT_FDCWD, target);
	if (tr) return tr;
	vfs_dentry_t *mpd = mount_point_lookup(ktarget);
	if (!mpd) return task_current()->walk_denied ? -EACCES : -ENOENT;
	/* the names first, then the flags, then the right: Linux's order */
	if (flags & MS_NOUSER) return -EINVAL;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	/* Landlock: a confined task changes no mount (one over an allowed path
	 * would bring any tree there), as Linux's hook_sb_mount */
	if (task_current()->landlock) return -EPERM;
	/* The target by the path its walk took, links resolved, as Linux records
	 * the mount point: systemd mounts on /proc/self/fd/N (mount_nofollow) and
	 * then finds the mount in mountinfo, and a remount or umount by the
	 * real path must find it too (mnt_path). */
	{
		PATHBUF(real);
		if (real && vfs_real_path(ktarget, real) == 0) memcpy(ktarget, real, strlen(real) + 1);
	}

	/* One call does one thing, and the first of these it names is it: remount,
	 * bind, change of type, move, else a new mount. What the others would need
	 * is ignored, so MS_BIND | MS_PRIVATE is a bind (container runtimes pass
	 * that) and not a type change with a flag too many. */
	if (flags & MS_REMOUNT) return vfs_remount(ktarget, flags, opts);   /* opts: new values for some */

	/* mount --bind DIR TARGET: the same tree seen at a second place, as chroots and
	 * containers build their /dev, /home and sockets. Mounts are kept per
	 * dentry, so the mounts below the source show at the target either way
	 * (MS_REC or not). A file binds onto a file (systemd's ProtectHostname=
	 * binds /proc/sys/kernel/hostname onto itself, InaccessiblePaths= an empty
	 * node over a file); a directory onto a file or the reverse is ENOTDIR,
	 * as Linux's graft_tree. A tree on an unbindable mount is EINVAL. The new
	 * place has the options of the mount its source is on (nosuid stays
	 * nosuid); the call's own are for a remount of it to give. */
	if (flags & MS_BIND) {
		int sr = mount_source_path(source, ksrc);
		if (sr) return sr;
		if (vfs_mount_unbindable_at(ksrc)) return -EINVAL;
		/* kept: a cgroupfs or /proc/PID name gets a dentry the mount can hold */
		vfs_dentry_t *src = vfs_dentry_resolve_kept(ksrc);
		vfs_dentry_t *mp = src ? vfs_dentry_resolve_kept(ktarget) : NULL;
		long br = !src || !mp || !src->inode || !mp->inode ? -ENOENT
		        : S_ISDIR(src->inode->mode) != S_ISDIR(mp->inode->mode) ? -ENOTDIR
		        : vfs_bind(current_mnt_ns(), mp, src, ktarget, vfs_path_mnt_flags(ksrc));
		if (mp) vfs_dentry_unpin(mp);
		if (src) vfs_dentry_unpin(src);
		return br;
	}

	/* mount --make-{private,slave,unbindable,shared}[r]: source and fstype
	 * are ignored and may be NULL (unshare -m, systemd, container runtimes).
	 * The type of the mount whose root target is (kernel/mnt_prop.c), and
	 * with MS_REC of the mounts below it: one type at a time, nothing else. */
	if (flags & MS_PROPAGATION) {
		unsigned long type = flags & MS_PROPAGATION;
		if ((type & (type - 1)) || (flags & ~(MS_PROPAGATION | MS_REC | MS_SILENT)))
			return -EINVAL;
		return vfs_mount_set_propagation(ktarget, type, (flags & MS_REC) != 0);
	}

	if (flags & MS_MOVE) {
		int sr = mount_source_path(source, ksrc);
		if (sr) return sr;
		return vfs_move_mount(ksrc, ktarget);
	}

	if (!fstype) return -EINVAL;   /* a new mount names its type (Linux do_new_mount) */
	if (strncpy_from_user(kfstype, fstype, sizeof(kfstype)) < 0) return -EFAULT;
	unsigned long mflags = mnt_flags_of(flags);

	/* a type this kernel does not have is ENODEV, as on Linux: tools probe for
	 * filesystems that way (LTP took xfs and btrfs for present on EINVAL). Every
	 * type alike: cgroup (v1), binfmt_misc, pstore, efivarfs, securityfs and
	 * configfs answered 0 having mounted nothing, and systemd, not finding the
	 * mount it was told was made, failed with a protocol error. */
	int props = vfs_fstype_props(kfstype);
	if (props < 0) return props;
	if (props & FS_ON_DISK) return mount_block_fs(source, ktarget, kfstype, mflags, opts, mpd);

	/* the source as given, Linux's mnt_devname: "tmpfs", "overlay"; none given is "none" */
	char kname[128] = "none";
	if (source && strncpy_from_user(kname, source, sizeof(kname)) < 0) return -EFAULT;
	kname[sizeof(kname) - 1] = '\0';
	return vfs_mount_src(ktarget, kfstype, (void *)opts, mflags, kname);
}

static long sys_mount(const char *source, const char *target, const char *fstype,
                      unsigned long flags, const void *data)
{
	/* The magic number every caller had to pass before Linux 2.4 sits where flags
	 * are now: taken off whole, or its bits read as MS_PRIVATE and MS_SLAVE.
	 * bubblewrap still passes it. */
	if ((flags & MS_MGC_MSK) == MS_MGC_VAL) flags &= ~MS_MGC_MSK;
	char *buf = kmalloc(2 * PATH_MAX + MOUNT_OPTS_MAX);
	if (!buf) return -ENOMEM;
	/* a bad name is EFAULT whatever the call would do with it, and so are bad options */
	if ((fstype && strncpy_from_user(buf, fstype, PATH_MAX) < 0) ||
	    (source && strncpy_from_user(buf, source, PATH_MAX) < 0)) {
		kfree(buf);
		return -EFAULT;
	}
	char *opts = buf + 2 * PATH_MAX;
	long r = mount_opts_in(data, opts);
	if (r >= 0) r = sys_mount_in(source, target, fstype, flags, r ? opts : NULL, buf, buf + PATH_MAX);
	kfree(buf);
	return r;
}

#define MNT_FORCE       1
#define MNT_DETACH      2
#define MNT_EXPIRE      4
#define UMOUNT_NOFOLLOW 8

static long umount2_path(process_t *me, const char *kpath, int flags);
static void umount_notify(const char *kpath);

static long sys_umount2(const char *target, int flags)
{
	/* as Linux: unknown bits, and MNT_EXPIRE with FORCE or DETACH, are EINVAL;
	 * MNT_FORCE asks filesystems that can abort pending I/O, none here does */
	if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -EINVAL;
	if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -EINVAL;
	if (task_current()->landlock) return -EPERM;   /* Landlock: as mount */
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int r = resolve_path(kpath, AT_FDCWD, target);
	if (r) return r;
	/* Linux ksys_umount: the lookup (ENOENT, ENAMETOOLONG, ...) comes before
	 * can_umount's may_mount (EPERM) and its EINVAL for a non-mountpoint */
	process_t *me = task_current();
	me->walk_keep_expire = 1;
	r = umount2_path(me, kpath, flags);
	me->walk_keep_expire = 0;
	return r;
}

static long umount2_path(process_t *me, const char *kpath, int flags)
{
	if (!vfs_dentry_resolve(kpath)) return me->walk_denied ? -EACCES : -ENOENT;
	if (!capable_task(me, CAP_SYS_ADMIN)) return -EPERM;
	/* UMOUNT_NOFOLLOW: a symlink names itself, never a mountpoint (LTP umount2_02) */
	vfs_stat_t st;
	if ((flags & UMOUNT_NOFOLLOW) && vfs_lstat(kpath, &st) == 0 && S_ISLNK(st.mode)) return -EINVAL;
	int r = (flags & MNT_EXPIRE) ? vfs_umount_expire(kpath) : vfs_umount(kpath, flags & MNT_DETACH);
	if (r == 0) umount_notify(kpath);
	return r == 0 || r == -EBUSY || r == -EAGAIN || r == -ENOENT ? r : -EINVAL;
}

/* the watches on what was unmounted end (inotify_unmount), by canonical path */
static void umount_notify(const char *kpath)
{
	char *c = kmalloc(PATH_MAX);
	if (!c) return;
	strncpy(c, kpath, PATH_MAX - 1);
	c[PATH_MAX - 1] = '\0';
	path_normalize(c);
	inotify_unmount(c);
	kfree(c);
}

static long sys_sethostname(const char *name, size_t len)
{
	uts_namespace_t *ns = current_uts();
	/* The name belongs to the caller's UTS namespace: CAP_SYS_ADMIN over the
	 * user namespace that owns it, as Linux. A user namespace made inside a
	 * shared UTS namespace does not own it. */
	if (!uts_ns_may_set()) return -EPERM;   /* CAP_SYS_ADMIN over the namespace's owner */
	if (len >= sizeof(ns->nodename)) return -EINVAL;
	if (!access_ok(name, len)) return -EFAULT;
	if (copy_from_user(ns->nodename, name, len) != 0) return -EFAULT;
	ns->nodename[len] = '\0';
	uts_proc_notify();
	return 0;
}

static long sys_time_syscall(long *tloc)
{
	int64_t s, n; ranix_walltime(&s, &n);   /* real wall-clock (RTC-based) */
	long t = (long)s;
	if (tloc && copy_to_user(tloc, &t, sizeof(t)) != 0) return -EFAULT;
	return t;
}

static long sys_clock_nanosleep(int clkid, int flags,
                                linux_timespec_t *req, linux_timespec_t *rem)
{
	if (flags & ~1) return -EINVAL;
	if (clkid == 3) return -EOPNOTSUPP;   /* CLOCK_THREAD_CPUTIME_ID: no sleeping on it, as Linux */
	linux_timespec_t k, now;
	if (!req) return -EFAULT;
	if (copy_from_user(&k, req, sizeof(k)) != 0) return -EFAULT;
	if (k.tv_sec < 0 || k.tv_nsec < 0 || k.tv_nsec >= 1000000000L) return -EINVAL;
	int nowr = 0;
	if (clkid == CLOCK_REALTIME || clkid == CLOCK_TAI) {
		real_time(&now.tv_sec, &now.tv_nsec);
		if (clkid == CLOCK_TAI) now.tv_sec += clock_tai_offset();
	}
	else if (clkid == CLOCK_MONOTONIC || clkid == CLOCK_BOOTTIME) mono_time(&now.tv_sec, &now.tv_nsec);
	else nowr = -22;
	if (nowr) return nowr;
	if (clkid == CLOCK_BOOTTIME) {   /* BOOTTIME = MONOTONIC + the time spent in suspend */
		int64_t bs, bn;
		clock_boot_offset(&bs, &bn);
		now.tv_sec += bs; now.tv_nsec += bn;
		if (now.tv_nsec >= 1000000000L) { now.tv_sec++; now.tv_nsec -= 1000000000L; }
	}
	{   /* now on the caller's time namespace clock, as an absolute req is */
		int64_t off = timens_offset_ns(clkid);
		now.tv_sec += off / 1000000000LL; now.tv_nsec += off % 1000000000LL;
		if (now.tv_nsec >= 1000000000L) { now.tv_sec++; now.tv_nsec -= 1000000000L; }
		if (now.tv_nsec < 0) { now.tv_sec--; now.tv_nsec += 1000000000L; }
	}
	if (flags & 1) {                 /* TIMER_ABSTIME: an instant, not a span */
		k.tv_sec  -= now.tv_sec;
		k.tv_nsec -= now.tv_nsec;
		if (k.tv_nsec < 0) { k.tv_sec--; k.tv_nsec += 1000000000L; }
		if (k.tv_sec < 0) return 0;  /* already past */
		rem = NULL;                  /* an instant needs no remainder */
	}
	return sleep_for(&k, rem);
}

#define CLD_EXITED    1
#define CLD_KILLED    2
#define CLD_DUMPED    3
#define CLD_TRAPPED   4
#define CLD_STOPPED   5
#define CLD_CONTINUED 6
#define WAIT_LINUX_ONLY 0xe0000000   /* __WNOTHREAD, __WALL, __WCLONE: accepted, no effect */

/* the wait4 status word as waitid's si_code and si_status */
static void waitid_code(const wait_snap_t *ws, int *code, int *status)
{
	int st = ws->status;
	if (st == 0xffff) { *code = CLD_CONTINUED; *status = SIGCONT; }
	else if ((st & 0xff) == 0x7f) {
		*status = (st >> 8) & 0xff;
		*code = ws->trapped ? CLD_TRAPPED : CLD_STOPPED;
	}
	else if (st & 0x7f) { *code = (st & 0x80) ? CLD_DUMPED : CLD_KILLED; *status = st & 0x7f; }
	else { *code = CLD_EXITED; *status = (st >> 8) & 0xff; }
}

/* waitid(2): Linux kernel_waitid. Options need at least one of WEXITED,
 * WSTOPPED, WCONTINUED; WNOWAIT leaves the child waitable. The siginfo gets
 * si_code CLD_*, si_pid, si_uid (the child's real uid) and si_status. */
static long sys_waitid(int idtype, int id, void *infop, int options, void *rusage)
{
	if (idtype < 0 || idtype > 3) return -EINVAL;   /* P_ALL, P_PID, P_PGID, P_PIDFD */
	if (options & ~(WNOHANG | WNOWAIT | WEXITED | WUNTRACED | WCONTINUED | WAIT_LINUX_ONLY))
		return -EINVAL;
	if (!(options & (WEXITED | WUNTRACED | WCONTINUED))) return -EINVAL;
	pid_t wpid = (idtype == 0) ? -1 : (idtype == 1) ? (pid_t)id : -(pid_t)id;
	int nonblock = 0;
	if (idtype == 3) {   /* the child a pidfd names; an O_NONBLOCK one does not wait (Linux 5.10) */
		int e = pidfd_target(id, &wpid, &nonblock);
		if (e) return e;
		if (wpid <= 0) return -ECHILD;   /* not in the caller's pid namespace */
	}
	wait_snap_t ws = { 0 };
	long r = do_waitpid(wpid, &ws, (options & ~WAIT_LINUX_ONLY) | (nonblock ? WNOHANG : 0), rusage);
	if (r < 0) return r;
	if (r == 0 && nonblock && !(options & WNOHANG)) return -EAGAIN;
	if (infop) {
		/* siginfo_t for SIGCHLD; si_pid stays 0 when WNOHANG found nothing */
		uint8_t si[128];
		sigqueue_t q = { 0 };
		if (r) {   /* _sigchld: pid, uid, then si_status where sigval would be */
			int code, status;
			waitid_code(&ws, &code, &status);
			q.si_signo = SIGCHLD;
			q.si_code = code;
			q.si_pid = (pid_t)r;
			q.si_uid = from_kuid(current_user_ns(), ws.uid);
			q.si_value = (uint32_t)status;
		}
		sig_put_siginfo(si, &q);
		if (copy_to_user(infop, si, 32) != 0) return -EFAULT;   /* the head, as before */
	}
	return 0;
}

/* 1 when fd would block for `want` (poll bits) now; one that cannot be polled never does */
static int splice_would_block(int fd, int want)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return 0;
	int r = f->inode && f->inode->fops && f->inode->fops->poll ? f->inode->fops->poll(f) : want;
	fput(f);
	return !(r & want);
}

#define SPLICE_F_NONBLOCK 2

static long sys_splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                       size_t len, unsigned int flags)
{
	KBUF(buf, 4096);
	if (!buf) return -ENOMEM;
	size_t done = 0;
	off_t oin = 0, oout = 0;
	/* As on Linux, one end must be a pipe, and a pipe end takes no offset. Without
	 * that rule splice was a general copy: an unprivileged caller could pour 2 GB
	 * of /dev/zero into a file on the RAM-backed root in one call, in the kernel
	 * the whole time (found by test_fuzz: soft lockups, then the OOM killer). */
	process_t *p = task_current();
	vfs_file_t *fi = fget(p->fds, fd_in);
	vfs_file_t *fo = fget(p->fds, fd_out);
	/* the access mode counts first, as Linux's do_splice checks FMODE_READ and
	 * FMODE_WRITE before anything else: a directory or an inotify descriptor as
	 * the target is EBADF */
	int bad = !fi || !fo || (fi->flags & 3) == O_WRONLY || (fo->flags & 3) == O_RDONLY;
	/* a file with no inode of its own (epoll, eventfd, timerfd, signalfd, a
	 * pidfd, io_uring...) has no splice_read or splice_write: EINVAL, as Linux,
	 * at once. Ranix went on to wait on the empty pipe at the other end, for
	 * ever (LTP splice07 hung at pipe -> epoll). */
#define SPLICE_ANON(f) ((f) && (f)->inode && (f)->inode->fops && (f)->inode->fops->anon_name)
	int anon = SPLICE_ANON(fi) || SPLICE_ANON(fo);
#undef SPLICE_ANON
	int pin  = fi && fi->inode && S_ISFIFO(fi->inode->mode);
	int pout = fo && fo->inode && S_ISFIFO(fo->inode->mode);
	/* as Linux, not into a file opened O_APPEND: splice writes at a position
	 * (LTP splice03 wanted EINVAL, Ranix wrote) */
	int append = fo && !pout && (fo->flags & O_APPEND);
	/* a directory has no splice_read or splice_write: EINVAL, as Linux (it
	 * reached read and said EISDIR; LTP splice07) */
	int dir = (fi && fi->inode && S_ISDIR(fi->inode->mode)) || (fo && fo->inode && S_ISDIR(fo->inode->mode));
	if (fi) fput(fi);
	if (fo) fput(fo);
	if (bad) return -EBADF;
	if ((!pin && !pout) || append || dir || anon) return -EINVAL;
	if ((pin && off_in) || (pout && off_out)) return -ESPIPE;
	if (off_in  && copy_from_user(&oin,  off_in,  sizeof(oin))  != 0) return -EFAULT;
	if (off_out && copy_from_user(&oout, off_out, sizeof(oout)) != 0) return -EFAULT;
	if (oin < 0 || oout < 0) return -EINVAL;
	/* the flag is about the pipe; the other end goes by its own O_NONBLOCK */
	if ((flags & SPLICE_F_NONBLOCK) && len &&
	    ((pin && splice_would_block(fd_in, 0x0019)) || (pout && splice_would_block(fd_out, 0x000c))))
		return -EAGAIN;
	/* an endless source and sink must stay killable */
	if (len > 0x7ffff000UL) len = 0x7ffff000UL;
	while (done < len) {
		if (task_has_actionable_signal()) { if (done == 0) return -EINTR; break; }
		cond_resched();   /* the kernel is not preemptible: a long copy shares the CPU */
		/* once something moved, return rather than wait for more: from the
		 * pipe, or from a socket or a terminal */
		if (done && (splice_would_block(fd_in, 0x0019) ||
		             (pout && splice_would_block(fd_out, 0x000c)))) break;
		size_t chunk = len - done;
		if (chunk > 4096) chunk = 4096;
		if (off_in) vfs_seek(fd_in, oin, 0);
		long r = vfs_kread_fd(fd_in, buf, chunk);
		if (r <= 0) { if (done == 0) return r; break; }
		oin += r;
		if (off_out) vfs_seek(fd_out, oout, 0);
		long w = vfs_kwrite_fd(fd_out, buf, (size_t)r);
		if (w < 0) { if (done == 0) return w; break; }
		oout += w;
		done += (size_t)w;
		if (w < r) break;
	}
	if (off_in  && copy_to_user(off_in,  &oin,  sizeof(oin))  != 0) return -EFAULT;
	if (off_out && copy_to_user(off_out, &oout, sizeof(oout)) != 0) return -EFAULT;
	return (long)done;
}

/* One pipe end's I/O, SPLICE_F_NONBLOCK making it non-blocking whatever the
 * end's own O_NONBLOCK: through a copy of the open file, as vfs_pio does. */
static ssize_t pipe_end_io(vfs_file_t *f, void *buf, size_t len, int write, unsigned int flags)
{
    vfs_file_t c;
    memcpy(&c, f, sizeof c);
    if (flags & SPLICE_F_NONBLOCK) c.flags |= O_NONBLOCK;
    return write ? f->inode->fops->write(&c, buf, len) : f->inode->fops->read(&c, buf, len);
}

/* tee(2), as Linux: copies up to len bytes from one pipe to another and leaves
 * them in the first. Both must be pipes, and not the same one (EINVAL). Ranix
 * had no tee (ENOSYS: LTP tee01-02). */
static long sys_tee(int fd_in, int fd_out, size_t len, unsigned int flags)
{
    process_t *p = task_current();
    vfs_file_t *fi = fget(p->fds, fd_in), *fo = fget(p->fds, fd_out);
    long r;
    if (!fi || !fo || (fi->flags & 3) == O_WRONLY || (fo->flags & 3) == O_RDONLY) r = -EBADF;
    else if (!pipe_of(fi) || !pipe_of(fo) || pipe_of(fi) == pipe_of(fo)) r = -EINVAL;
    else {
        if (len > 65536) len = 65536;
        uint8_t *k = kmalloc(len ? len : 1);
        r = k ? pipe_peek(fi, k, len, flags & SPLICE_F_NONBLOCK) : -ENOMEM;
        if (r > 0) {
            int kb = fop_kbuf_enter();   /* kernel memory, as splice */
            r = pipe_end_io(fo, k, (size_t)r, 1, flags);
            fop_kbuf_leave(kb);
        }
        kfree(k);
    }
    if (fi) fput(fi);
    if (fo) fput(fo);
    return r;
}

/* vmsplice(2): the caller's memory into a pipe (the write end) or out of it
 * (the read end); Ranix copies, as Linux does without SPLICE_F_GIFT. EBADF for
 * anything but a pipe, EINVAL past IOV_MAX segments. Ranix had none (ENOSYS:
 * LTP vmsplice01-04). */
static long sys_vmsplice(int fd, const void *uiov, unsigned long nr, unsigned int flags)
{
    if (nr > 1024) return -EINVAL;
    vfs_file_t *f = fget(task_current()->fds, fd);
    if (!f || !pipe_of(f)) { if (f) fput(f); return -EBADF; }
    int write = (f->flags & 3) != O_RDONLY;
    long done = 0, r = 0;
    for (unsigned long i = 0; i < nr; i++) {
        struct { void *base; size_t len; } v;
        if (copy_from_user(&v, (const char *)uiov + i * sizeof v, sizeof v) != 0) { r = -EFAULT; break; }
        if (!v.len) continue;
        if (!access_ok(v.base, v.len)) { r = -EFAULT; break; }
        /* Into a pipe, as Linux: wait for room only while nothing has gone in,
         * then put in what fits and return. A write of the whole waited for
         * the whole: a 128 KB vmsplice into a 64 KB pipe drained by the same
         * thread hung (LTP vmsplice01). The first piece, at most PIPE_BUF,
         * waits (the pipe takes it whole); the rest only fills the room left. */
        if (write && !done) {
            size_t first = v.len < 4096 ? v.len : 4096;
            r = pipe_end_io(f, v.base, first, 1, flags);   /* may wait for room */
            if (r == (long)first && v.len > first) {
                long more = pipe_end_io(f, (char *)v.base + first, v.len - first, 1, flags | SPLICE_F_NONBLOCK);
                if (more > 0) r += more;
            }
        } else if (write) {
            r = pipe_end_io(f, v.base, v.len, 1, flags | SPLICE_F_NONBLOCK);
            if (r == -EAGAIN) break;   /* full: what went in is the answer */
        } else {
            r = pipe_end_io(f, v.base, v.len, 0, flags);
        }
        if (r < 0) break;
        done += r;
        if ((size_t)r < v.len) break;
    }
    fput(f);
    return done ? done : r;
}

#define FALLOC_FL_KEEP_SIZE  1
#define FALLOC_FL_PUNCH_HOLE 2

static long sys_fallocate(int fd, int mode, off_t offset, off_t len)
{
	if (offset < 0 || len <= 0) return -EINVAL;
	/* PUNCH_HOLE must come with KEEP_SIZE (Linux); collapse, zero and insert
	 * ranges are not here */
	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE)) return -EOPNOTSUPP;
	if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE)) return -EOPNOTSUPP;

	process_t  *p = task_current();
	vfs_file_t *f = fd_get(p->fds, fd);
	if (!f || !f->inode) return -EBADF;
	if ((f->flags & 3) == O_RDONLY) return -EBADF;   /* not open for writing */
	vfs_inode_t *in = f->inode;
	if (S_ISDIR(in->mode)) return -EISDIR;
	if (!S_ISREG(in->mode)) return -EBADF;         /* ESPIPE-ish; Linux: EBADF/ENODEV */
	/* Linux vfs_fallocate: immutable takes nothing; append-only only plain allocation */
	if (IS_IMMUTABLE(in) || (IS_APPEND(in) && (mode & FALLOC_FL_PUNCH_HOLE))) return -EPERM;
	if (vfs_inode_write_busy(in)) return -ETXTBSY;
	/* An end past the largest file size is EFBIG for every mode, KEEP_SIZE
	 * and PUNCH_HOLE too (Linux's vfs_fallocate; LTP fallocate02) */
	if ((uint64_t)offset + (uint64_t)len > 0x7fffffffffffffffULL) return -EFBIG;

	if (mode & FALLOC_FL_PUNCH_HOLE) {   /* the range reads zeros; the size stays */
		if (in->seals & 0x18) return -EPERM;   /* a memfd sealed against writes */
		if (!in->fops || !in->fops->punch_hole) return -EOPNOTSUPP;
		uint64_t l = (uint64_t)offset + (uint64_t)len < (uint64_t)offset ? ~0ULL - (uint64_t)offset : (uint64_t)len;
		vfs_remove_privs(in);   /* Linux file_modified: a change of contents */
		return in->fops->punch_hole(in, (uint64_t)offset, l);
	}
	/* Allocation is the filesystem's: it reserves real space or fails (ENOSPC),
	 * and one that cannot is EOPNOTSUPP. Growing the file with truncate reserved
	 * nothing, so on a full tmpfs fallocate went on succeeding (LTP fallocate05). */
	if (!in->fops || !in->fops->fallocate) return -EOPNOTSUPP;
	uint64_t need = (uint64_t)offset + (uint64_t)len;
	if (!(mode & FALLOC_FL_KEEP_SIZE) && need > in->size && vfs_seal_resize(in, need))
		return -EPERM;   /* a memfd sealed against growing */
	vfs_remove_privs(in);   /* Linux file_modified: an allocation is a write */
	return in->fops->fallocate(in, mode, (uint64_t)offset, (uint64_t)len);
}

#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE  2
#define RENAME_WHITEOUT  4

static long sys_renameat2(int odfd, const char *op, int ndfd, const char *np, unsigned int flags)
{
	if (flags & ~(unsigned)(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) return -EINVAL;
	if ((flags & RENAME_NOREPLACE) && (flags & RENAME_EXCHANGE)) return -EINVAL;
	/* as Linux do_renameat2: a whiteout with an exchange is an invalid request
	 * (EINVAL) before it is an unsupported one (LTP renameat201 case 6) */
	if ((flags & RENAME_WHITEOUT) && (flags & RENAME_EXCHANGE)) return -EINVAL;
	if (flags & RENAME_WHITEOUT) return -EOPNOTSUPP;   /* no overlay whiteouts */
	if (!flags) return sys_renameat(odfd, op, ndfd, np);

	/* NOREPLACE and EXCHANGE are one step in the filesystem (vfs_rename_flags):
	 * the exchange was three renames through a temporary name, so a crash or
	 * another task could see one name gone, and every error read ENOENT */
	char *ko = kmalloc(PATH_MAX);
	char *kn = kmalloc(PATH_MAX);
	long ret;
	int r;
	if (!ko || !kn) ret = -ENOMEM;
	else if ((r = resolve_path(ko, odfd, op)) || (r = resolve_path(kn, ndfd, np))) ret = r;
	else ret = vfs_rename_flags(ko, kn, (flags & RENAME_EXCHANGE) ? VFS_RENAME_EXCHANGE : VFS_RENAME_NOREPLACE);
	kfree(ko);
	kfree(kn);
	return ret;
}

static long sys_copy_file_range(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                                size_t len, unsigned int flags)
{
	if (flags) return -EINVAL;   /* no flags defined */
	/* Linux: both ends regular files, in open for reading, out for writing */
	process_t *p = task_current();
	vfs_file_t *fi = fget(p->fds, fd_in);
	vfs_file_t *fo = fget(p->fds, fd_out);
	/* Linux order: a missing fd, then generic_file_rw_checks (directory EISDIR,
	 * anything but a regular file EINVAL), then the open modes (EBADF) */
	int nofd = !fi || !fo;
	int bad = !nofd && ((fi->flags & 3) == O_WRONLY || (fo->flags & 3) == O_RDONLY ||
	                    (fo->flags & O_APPEND));
	int reg = fi && fo && fi->inode && fo->inode && S_ISREG(fi->inode->mode) && S_ISREG(fo->inode->mode);
	int dir = fi && fo && fi->inode && fo->inode && (S_ISDIR(fi->inode->mode) || S_ISDIR(fo->inode->mode));
	/* one file: the same inode, or two copies of one (ext2 hands each open its
	 * own vfs inode) on one filesystem */
	vfs_stat_t si = {0}, so = {0};   /* as fstat sees them: a copy's own fields may lag */
	if (reg) { vfs_inode_getattr(fi->inode, &si); vfs_inode_getattr(fo->inode, &so); }
	int same = reg && (fi->inode == fo->inode || (fi->sdev && fi->sdev == fo->sdev && si.ino == so.ino));
	uint64_t size_in = si.size;
	/* generic_copy_file_checks, before a byte moves: swap owns its blocks
	 * (ETXTBSY), an immutable target takes no write (EPERM). Found by the write
	 * after the read, they left the source's position moved on (LTP
	 * copy_file_range02's overlap case then saw no overlap). */
	int swap = reg && (fi->inode->swapfile || fo->inode->swapfile);
	int immut = reg && IS_IMMUTABLE(fo->inode);
	off_t in_pos = fi ? fi->pos : 0, out_pos = fo ? fo->pos : 0;
	if (fi) fput(fi);
	if (fo) fput(fo);
	if (nofd) return -EBADF;
	if (dir) return -EISDIR;
	if (!reg) return -EINVAL;
	if (bad) return -EBADF;
	if (swap) return -ETXTBSY;
	if (immut) return -EPERM;
	KBUF(buf, 4096);
	if (!buf) return -ENOMEM;
	/* When an offset pointer is given, read/write at that offset (pread and
	 * pwrite) and advance the caller's copy, the fd's own position untouched;
	 * otherwise the fd position is used and advances (read and write). The fd
	 * positions moved before: an offset given for one side was set as that fd's
	 * position (LTP copy_file_range01: 1524 failures). */
	off_t in_off = in_pos, out_off = out_pos;
	if (off_in  && copy_from_user(&in_off,  off_in,  sizeof(in_off))  != 0) return -EFAULT;
	if (off_out && copy_from_user(&out_off, off_out, sizeof(out_off)) != 0) return -EFAULT;
	if (in_off < 0 || out_off < 0) return -EINVAL;
	/* Linux generic_copy_file_checks: offsets that would wrap are EOVERFLOW; the
	 * count is cut at the source's end, then the ranges of one file must not
	 * overlap (EINVAL) */
	if ((uint64_t)in_off + len < (uint64_t)in_off || (uint64_t)out_off + len < (uint64_t)out_off)
		return -EOVERFLOW;
	uint64_t cnt = (uint64_t)in_off >= size_in ? 0 : len;
	if (cnt > size_in - (uint64_t)in_off) cnt = size_in - (uint64_t)in_off;
	if (same && cnt && (uint64_t)out_off + cnt > (uint64_t)in_off && (uint64_t)out_off < (uint64_t)in_off + cnt)
		return -EINVAL;

	size_t done = 0;
	/* an endless source and sink must stay killable */
	if (len > 0x7ffff000UL) len = 0x7ffff000UL;
	while (done < len) {
		if (task_has_actionable_signal()) { if (done == 0) return -EINTR; break; }
		cond_resched();
		size_t chunk = len - done; if (chunk > 4096) chunk = 4096;
		int kb = fop_kbuf_enter();   /* buf is the kernel's */
		long r = off_in ? vfs_pread(fd_in, buf, chunk, in_off) : vfs_read(fd_in, buf, chunk);
		long w = r <= 0 ? 0 : off_out ? vfs_pwrite(fd_out, buf, (size_t)r, out_off) : vfs_write(fd_out, buf, (size_t)r);
		fop_kbuf_leave(kb);
		if (r <= 0) { if (done == 0 && r < 0) return r; break; }
		if (w < 0) {
			if (!off_in) vfs_seek(fd_in, in_off, SEEK_SET);   /* give back what was read */
			if (done == 0) return w;
			break;
		}
		if (w < r && !off_in) vfs_seek(fd_in, in_off + w, SEEK_SET);   /* give back what was read but not written */
		in_off  += w;
		out_off += w;
		done    += (size_t)w;
		if (w < r) break;
	}

	if (off_in  && copy_to_user(off_in,  &in_off,  sizeof(in_off))  != 0) return -EFAULT;
	if (off_out && copy_to_user(off_out, &out_off, sizeof(out_off)) != 0) return -EFAULT;
	return task_io_called(task_io_called((long)done, 0), 1);
}

/* ── system control & odds and ends ──────────────────────────────────────────
 * reboot/poweroff, the kernel log (syslog), resource limits (prlimit64),
 * scheduler affinity (a stub — we don't pin), prctl (mostly process name),
 * getrandom (drains the splitmix64 PRNG in syscall.c), and statx. Grouped here
 * as the miscellaneous tail of the syscall surface.
 * ───────────────────────────────────────────────────────────────────────── */

static long sys_reboot(int magic1, int magic2, int cmd, void *arg)
{
	(void)arg;
	/* kernel/claim.c: somebody else holds "reboot" (an agent's test, a person's
	 * download): a machine reboot by anyone but init (fjord-sys runs its own check,
	 * with a person's override) fails with EBUSY. Before the capability check, so
	 * the refusal names the claim even to an unprivileged caller (claims are public
	 * in /dev/claim), and a test can prove the gate without the power to reboot. */
	if ((uint32_t)magic1 == 0xfee1dead &&
	    ((uint32_t)cmd == 0x01234567u || (uint32_t)cmd == 0xCDEF0123u || (uint32_t)cmd == 0x4321FEDCu ||
	     (uint32_t)cmd == LINUX_REBOOT_CMD_KEXEC) &&
	    current_pid_ns() == &init_pid_ns) {
		process_t *me = task_current();
		if (me->tgid != 1 && claim_reboot_check(me)) return -EBUSY;
	}
	if (!capable_task(task_current(), CAP_SYS_BOOT)) return -EPERM;
	if ((uint32_t)magic1 != 0xfee1dead) return -EINVAL;
	if ((uint32_t)magic2 != 0x28121969 &&
	    (uint32_t)magic2 != 0x05121996 &&
	    (uint32_t)magic2 != 0x16041998 &&
	    (uint32_t)magic2 != 0x20112000) return -EINVAL;
	/* Inside a pid namespace reboot ends that namespace, not the machine: its init
	 * is killed and the rest goes with it (Linux reboot_pid_ns). A container must
	 * not be able to turn the host off. */
	{
		pid_namespace_t *ns = current_pid_ns();
		if (ns && ns != &init_pid_ns) {
			/* Linux reboot_pid_ns: only the restarts and halts mean something here */
			if ((uint32_t)cmd != 0x01234567u && (uint32_t)cmd != 0xCDEF0123u &&
			    (uint32_t)cmd != 0x4321FEDCu) return -EINVAL;
			process_t *init = ns->reaper;
			if (init) task_signal(init, SIGKILL);
			return 0;
		}
	}
	/* KEXEC: the loaded kernel instead of the firmware. Refused before
	 * anything is shut when nothing is loaded or the arch cannot. */
	int kexec = (uint32_t)cmd == LINUX_REBOOT_CMD_KEXEC;
	if (kexec && !kexec_loaded()) return -EINVAL;
	if (kexec && !arch_kexec_supported()) return -ENOSYS;
#if IS_ENABLED(CONFIG_FS_EXT2)
	ext2_sync_all();
#endif
	/* Ctrl-Alt-Del policy (kernel/sysrq.c): CAD_ON restarts at the keys,
	 * CAD_OFF (what init sets at boot) sends SIGINT to init instead */
	if (cmd == 0 || (uint32_t)cmd == 0x89ABCDEFu) {
		__atomic_store_n(&sysctl_ctrl_alt_del, cmd != 0, __ATOMIC_RELAXED);
		return 0;
	}
	if ((uint32_t)cmd != 0x01234567u && (uint32_t)cmd != 0xCDEF0123u &&
	    (uint32_t)cmd != 0x4321FEDCu && !kexec) return -EINVAL;
#if IS_ENABLED(CONFIG_FS_EXT2)
	ext2_shutdown_all();   /* only now: the commands above leave the system running */
#endif
	block_flush_all();
	fb_tty_sync();         /* no thread's turn comes after this line */
	kprintf(KERN_INFO "reboot: system going down\n");
	if (kexec) return kexec_execute();
	if ((uint32_t)cmd != 0x01234567u) /* HALT, POWER_OFF */
		board_poweroff();
	board_reset();
	for (;;) __asm__ volatile("" ::: "memory");
	return 0;
}

/* Linux check_syslog_permissions: with kernel.dmesg_restrict every action
 * takes CAP_SYSLOG (or CAP_SYS_ADMIN, which once stood for it); without it
 * anyone may read the whole log (3) and ask its size (10), and the rest
 * (read and clear, clear, the console's level) still take the capability.
 * Asked before anything else, as do_syslog does. */
static int syslog_permitted(int type)
{
	int restricted = dmesg_restrict || (type != 3 && type != 10);
	if (!restricted) return 1;
	process_t *cur = task_current();
	return capable_task(cur, CAP_SYSLOG) || capable_task(cur, CAP_SYS_ADMIN);
}

static long sys_syslog(int type, char *buf, int len)
{
	if (!syslog_permitted(type)) return -EPERM;
	if (type < 0 || type > 10) return -EINVAL;
	if (type >= 2 && type <= 4 && (len < 0 || !buf)) return -EINVAL;   /* Linux do_syslog: no buffer to read into (LTP syslog12) */
	if (type == 5) {                                  /* SYSLOG_ACTION_CLEAR (dmesg -C) */
		kprintf_read_syslog(NULL, 0, 1);
		return 0;
	}
	if ((type == 2 || type == 3 || type == 4) && buf && len > 0) {
		/* as much of the newest log as asked for, up to the whole ring; READ_ALL
		 * and READ_CLEAR only what came since the last clear (Linux clear_seq) */
		int since_clear = type != 2;
		size_t cap = since_clear ? kprintf_syslog_len() : kprintf_log_len();
		if ((size_t)len < cap) cap = (size_t)len;
		int order = 0;
		while ((4096UL << order) < cap) order++;
		uint64_t phys = (uint64_t)buddy_alloc(order);
		if (!phys) return -ENOMEM;
		char *tmp = (char *)PHYS_TO_VIRT(phys);
		size_t n = since_clear ? kprintf_read_syslog(tmp, cap, type == 4) : kprintf_read_log(tmp, cap);
		long r = copy_to_user(buf, tmp, n) == 0 ? (long)n : -14;
		buddy_free(phys, order);
		return r;
	}
	if (type == 10)
		return (long)kprintf_log_len();
	/* the console's share of the log (dmesg -n, -D, -E), as Linux: these
	 * answered 0 and changed nothing, so a boot script could not quiet the
	 * console before handing it to a person */
	static int saved_level = -1;
	if (type == 6) {                                  /* SYSLOG_ACTION_CONSOLE_OFF */
		if (saved_level < 0) saved_level = klog_get_console_level();
		klog_set_console_level(KLOG_ERR);
		return 0;
	}
	if (type == 7) {                                  /* SYSLOG_ACTION_CONSOLE_ON */
		if (saved_level >= 0) { klog_set_console_level(saved_level); saved_level = -1; }
		return 0;
	}
	if (type == 8) {                                  /* SYSLOG_ACTION_CONSOLE_LEVEL */
		if (len < 1 || len > 8) return -EINVAL;
		klog_set_console_level(klog_level_from_linux(len));
		saved_level = -1;
		return 0;
	}
	return 0;
}

static long do_utimensat(int dirfd, const char *path, const void *times, int flags, int kernel_times)
{
	vfs_inode_t *in = NULL;
	PATHBUF(lpath);
	if (!lpath) return -ENOMEM;
	int nofollow = path && (flags & 0x100 /* AT_SYMLINK_NOFOLLOW */);
	if (flags & ~(0x100 | 0x1000)) return -EINVAL;   /* AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH (do_utimes) */
	/* no name means the fd itself, which no link-following flag applies to
	 * (Linux do_utimes_fd: EINVAL; LTP utimensat01 case 32) */
	if (!path && (flags & 0x100) && !kernel_times) return -EINVAL;
	if (!path && dirfd == AT_FDCWD) return -EFAULT;   /* no name and no fd: Linux's user_path_at (LTP utimes01) */
	/* AT_EMPTY_PATH with "": the fd itself, an O_PATH one too (Linux 5.8+;
	 * systemd's futimens_opath and udev's node timestamps go this way) */
	int empty_path = 0;
	if (path && (flags & 0x1000) && !kernel_times) {
		char c;
		if (copy_from_user(&c, path, 1) != 0) return -EFAULT;
		if (c == '\0' && dirfd != AT_FDCWD) { path = NULL; nofollow = 0; empty_path = 1; }
	}
	/* the times are read and checked before the file is looked up, as Linux's
	 * utimensat copies them in before do_utimes */
	int64_t now_s, now_ns; ranix_walltime(&now_s, &now_ns);
	int64_t at_s = now_s, mt_s = now_s;
	uint32_t at_n = (uint32_t)now_ns, mt_n = (uint32_t)now_ns;
	int set_at = 1, set_mt = 1, explicit_times = 0;
	if (times) {
		struct { int64_t sec, nsec; } ts[2];
		if (kernel_times) memcpy(ts, times, sizeof(ts));
		else if (copy_from_user(ts, times, sizeof(ts)) != 0) return -EFAULT;
		for (int i = 0; i < 2; i++)
			if (ts[i].nsec != 0x3FFFFFFE && ts[i].nsec != 0x3FFFFFFF &&
			    (ts[i].nsec < 0 || ts[i].nsec >= 1000000000L)) return -EINVAL;
		if (ts[0].nsec == 0x3FFFFFFE) set_at = 0;          /* UTIME_OMIT */
		else if (ts[0].nsec != 0x3FFFFFFF) { at_s = ts[0].sec; at_n = (uint32_t)ts[0].nsec; explicit_times = 1; }
		if (ts[1].nsec == 0x3FFFFFFE) set_mt = 0;
		else if (ts[1].nsec != 0x3FFFFFFF) { mt_s = ts[1].sec; mt_n = (uint32_t)ts[1].nsec; explicit_times = 1; }
		/* Linux vfs_utimes: times given and not both UTIME_NOW is an explicit
		 * update (ATTR_TIMES_SET), an OMIT/NOW mix too: owner only, and EPERM
		 * on an immutable or append-only file (LTP utimensat01) */
		if (!(ts[0].nsec == 0x3FFFFFFF && ts[1].nsec == 0x3FFFFFFF) && (set_at || set_mt)) explicit_times = 1;
	}
	vfs_file_t *held = NULL;
	if (!path) {                                   /* futimens: dirfd is the fd */
		process_t *p = task_current();
		/* held: the times were copied in already, but the update itself may
		 * sleep while a sibling closes the fd (Linux do_utimes_fd's fdget) */
		/* an O_PATH fd names a file for AT_EMPTY_PATH, not for futimens (EBADF) */
		held = (p && p->fds) ? (empty_path ? fget_raw(p->fds, dirfd) : fget(p->fds, dirfd)) : NULL;
		if (!held || !held->inode) { if (held) fput(held); return -EBADF; }
		if (held->mnt_flags & MS_RDONLY) { fput(held); return -EROFS; }
		in = held->inode;
	} else if (nofollow) {                         /* the link itself; tar sets it dangling */
		int r = resolve_path(lpath, dirfd, path);
		if (r) return r;
	} else {
		PATHBUF(kp);
		if (!kp) return -ENOMEM;
		int r = resolve_path(kp, dirfd, path);
		if (r) return r;
		if (vfs_path_mnt_flags(kp) & MS_RDONLY) return -EROFS;
		vfs_dentry_t *d = vfs_dentry_resolve(kp);
		if (!d || !d->inode) return -ENOENT;
		if (vfs_dentry_readonly(d)) return -EROFS;
		in = d->inode;
	}

	vfs_iattr_t a = { .atime = at_s, .atime_nsec = at_n, .mtime = mt_s, .mtime_nsec = mt_n };
	if (set_at) a.valid |= ATTR_ATIME;
	if (set_mt) a.valid |= ATTR_MTIME;
	long r = nofollow ? vfs_lutimes(lpath, &a, explicit_times) : vfs_utimes_inode(in, &a, explicit_times);
	if (held) fput(held);
	return r;
}

static long sys_utimensat(int dirfd, const char *path, const void *times, int flags)
{
	return do_utimensat(dirfd, path, times, flags, 0);
}

static long sys_prlimit64(pid_t pid, int resource, const void *new_limit, void *old_limit)
{
	if (resource < 0 || resource >= RLIM_NLIMITS) return -EINVAL;
	if (old_limit && !access_ok(old_limit, 16)) return -EFAULT;
	if (new_limit && !access_ok(new_limit, 16)) return -EFAULT;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	if (pid && !task_may_control(p, CAP_SYS_RESOURCE)) { proc_put(p); return -1; } /* EPERM */
	rlimit_seed(p);
	if (old_limit) {
		uint64_t cur[2] = { p->rlim_cur[resource], p->rlim_max[resource] };
		if (copy_to_user(old_limit, cur, 16)) { if (pid) proc_put(p); return -EFAULT; }
	}
	long rc = 0;
	if (new_limit) {
		uint64_t nl[2];
		if (copy_from_user(nl, new_limit, 16)) rc = -14;
		else rc = do_setrlimit(p, resource, nl[0], nl[1]);
	}
	if (pid) proc_put(p);
	return rc;
}

static long sys_sched_yield(void) { yield(); return 0; }

static long sys_sched_setaffinity(pid_t pid, size_t len, const void *mask)
{
	if (len < 8) return -EINVAL;
	if (!access_ok(mask, len)) return -EFAULT;

	/* Pull the user cpu_set_t into a kernel cpumask, ignoring bits past NR_CPUS. */
	cpumask_t req;
	cpumask_clear(&req);
	size_t n = len < sizeof(req) ? len : sizeof(req);
	if (copy_from_user(&req, mask, n)) return -EFAULT;

	cpumask_t online;
	cpumask_set_first_n(smp_ncpus, &online);
	for (int i = 0; i < CPUMASK_LONGS; i++) req.bits[i] &= online.bits[i];
	if (cpumask_empty(&req)) return -EINVAL;            /* selects no online CPU */

	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	if (pid && !task_may_control(p, CAP_SYS_NICE)) { proc_put(p); return -1; } /* EPERM */

	/* online CPUs are below CONFIG_MAX_CPUS, so the request fits the task's
	 * mask; every online CPU is stored as the empty (unrestricted) mask */
	int all = cpumask_weight(&req) == smp_ncpus;
	task_cpus_t m = { { 0 } };
	for (int i = 0; !all && i < TASK_CPU_LONGS && i < CPUMASK_LONGS; i++) m.bits[i] = req.bits[i];
	task_affinity_swap(p, &m, NULL);

	int is_self = (p == task_current());
	if (pid) proc_put(p);
	if (is_self && !all) {
		/* re-evaluate placement: if the current CPU is now excluded, yield so
		 * the next enqueue reassigns us to an allowed CPU. */
		int cid = (int)arch_get_cpu_ctx()->cpu_id;
		if (!cpumask_test_cpu(cid, &req)) yield();
	}
	return 0;
}

static long sys_sched_getaffinity(pid_t pid, size_t len, void *mask)
{
	if (len < 8) return -EINVAL;
	if (!access_ok(mask, len)) return -EFAULT;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	task_cpus_t t;
	task_affinity_read(p, &t);
	if (pid) proc_put(p);
	cpumask_t m;
	cpumask_clear(&m);
	if (!task_cpus_any(&t)) cpumask_set_first_n(smp_ncpus, &m);
	else for (int i = 0; i < TASK_CPU_LONGS && i < CPUMASK_LONGS; i++) m.bits[i] = t.bits[i];
	size_t n = len < sizeof(m) ? len : sizeof(m);
	return copy_to_user(mask, &m, n) ? -14 : (long)n;
}

#define PR_SET_NAME    15
#define PR_GET_NAME    16
#define PR_SET_DUMPABLE 4
#define PR_GET_DUMPABLE 3
#define PR_SET_PDEATHSIG 1
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22

struct sock_filter { uint16_t code; uint8_t jt, jf; uint32_t k; };

/* Classic BPF as seccomp takes it: exactly Linux's seccomp_check_filter list.
 * seccomp_check (install) and seccomp_run_filter (kernel/syscall.c) both use
 * these names, so the two lists cannot drift apart. */
#define BPF_CLASS(c)    ((c) & 0x07)
#define BPF_OP(c)       ((c) & 0xf0)
#define BPF_X           0x08            /* ALU/JMP operand: X instead of k */
#define BPF_CL_ALU      0x04
#define BPF_CL_JMP      0x05
#define BPF_LD_IMM      0x00
#define BPF_LDX_IMM     0x01
#define BPF_ST          0x02
#define BPF_STX         0x03
#define BPF_RET_K       0x06
#define BPF_TAX         0x07
#define BPF_RET_A       0x16
#define BPF_LD_W_ABS    0x20
#define BPF_LD_MEM      0x60
#define BPF_LDX_MEM     0x61
#define BPF_LD_W_LEN    0x80
#define BPF_LDX_W_LEN   0x81
#define BPF_TXA         0x87
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR  0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_XOR 0xa0
#define BPF_JA   0x00
#define BPF_JEQ  0x10
#define BPF_JGT  0x20
#define BPF_JGE  0x30
#define BPF_JSET 0x40
#define BPF_MEMWORDS    16              /* scratch cells M[0..15] */
/* what a filter returns: an action, with data in the low 16 bits */
#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#define SECCOMP_RET_KILL_THREAD  0x00000000u
#define SECCOMP_RET_TRAP         0x00030000u
#define SECCOMP_RET_ERRNO        0x00050000u
#define SECCOMP_RET_USER_NOTIF   0x7fc00000u
#define SECCOMP_RET_TRACE        0x7ff00000u
#define SECCOMP_RET_LOG          0x7ffc0000u
#define SECCOMP_RET_ALLOW        0x7fff0000u

#define SECCOMP_DATA_SIZE 64            /* sizeof(struct seccomp_data) */

/* An instruction seccomp allows at all (operands are checked by the caller). */
static int seccomp_code_ok(uint16_t c)
{
	switch (BPF_CLASS(c)) {
	case BPF_CL_ALU:
		if (c == (BPF_CL_ALU | BPF_NEG)) return 1;
		if (c & ~(0xf0 | BPF_X | 0x07)) return 0;
		switch (BPF_OP(c)) {
		case BPF_ADD: case BPF_SUB: case BPF_MUL: case BPF_DIV: case BPF_OR:
		case BPF_AND: case BPF_LSH: case BPF_RSH: case BPF_XOR: return 1;
		}
		return 0;
	case BPF_CL_JMP:
		if (c == (BPF_CL_JMP | BPF_JA)) return 1;
		if (c & ~(0xf0 | BPF_X | 0x07)) return 0;
		switch (BPF_OP(c)) {
		case BPF_JEQ: case BPF_JGT: case BPF_JGE: case BPF_JSET: return 1;
		}
		return 0;
	}
	switch (c) {
	case BPF_LD_IMM: case BPF_LDX_IMM: case BPF_ST: case BPF_STX: case BPF_RET_K:
	case BPF_RET_A: case BPF_TAX: case BPF_TXA: case BPF_LD_W_ABS: case BPF_LD_MEM:
	case BPF_LDX_MEM: case BPF_LD_W_LEN: case BPF_LDX_W_LEN:
		return 1;
	}
	return 0;
}

/* Linux check_load_and_stores: a scratch cell is read only after every path
 * to the read has stored it. One bit per cell, carried forward; a jump target
 * keeps only the cells valid on all edges into it. */
static long seccomp_check_mem(const struct sock_filter *f, unsigned len)
{
	uint16_t *masks = kmalloc((size_t)len * sizeof(*masks));
	if (!masks) return -ENOMEM;
	memset(masks, 0xff, (size_t)len * sizeof(*masks));
	uint16_t valid = 0;
	long rc = 0;
	for (unsigned pc = 0; pc < len; pc++) {
		const struct sock_filter *i = &f[pc];
		valid &= masks[pc];
		if (i->code == BPF_ST || i->code == BPF_STX) {
			valid |= (uint16_t)(1u << i->k);
		} else if (i->code == BPF_LD_MEM || i->code == BPF_LDX_MEM) {
			if (!(valid & (1u << i->k))) { rc = -EINVAL; goto out; }
		} else if (i->code == (BPF_CL_JMP | BPF_JA)) {
			masks[pc + 1 + i->k] &= valid;
			valid = 0xffff;
		} else if (BPF_CLASS(i->code) == BPF_CL_JMP) {
			masks[pc + 1 + i->jt] &= valid;
			masks[pc + 1 + i->jf] &= valid;
			valid = 0xffff;
		}
	}
out:
	kfree(masks);
	return rc;
}

/* Refuse at install what Linux refuses (bpf_check_classic, then
 * seccomp_check_filter): EINVAL rather than a program that dies, loops or
 * reads outside seccomp_data when a syscall runs it. */
static long seccomp_check(const struct sock_filter *f, unsigned len)
{
	for (unsigned pc = 0; pc < len; pc++) {
		const struct sock_filter *i = &f[pc];
		uint16_t c = i->code;
		if (!seccomp_code_ok(c)) return -EINVAL;
		if (c == BPF_LD_W_ABS && (i->k >= SECCOMP_DATA_SIZE || (i->k & 3))) return -EINVAL;
		if ((c == BPF_ST || c == BPF_STX || c == BPF_LD_MEM || c == BPF_LDX_MEM) &&
		    i->k >= BPF_MEMWORDS) return -EINVAL;
		if (c == (BPF_CL_ALU | BPF_DIV) && i->k == 0) return -EINVAL;
		if ((c == (BPF_CL_ALU | BPF_LSH) || c == (BPF_CL_ALU | BPF_RSH)) && i->k >= 32) return -EINVAL;
		if (c == (BPF_CL_JMP | BPF_JA)) {
			if (i->k >= len - pc - 1) return -EINVAL;
		} else if (BPF_CLASS(c) == BPF_CL_JMP) {
			if (pc + i->jt + 1 >= len || pc + i->jf + 1 >= len) return -EINVAL;
		}
	}
	if (f[len - 1].code != BPF_RET_K && f[len - 1].code != BPF_RET_A) return -EINVAL;
	return seccomp_check_mem(f, len);
}

/* A chain, newest first. A node never changes once installed, so forks and
 * threads share it; each task holds one reference, to its newest node. */
struct seccomp_filter {
	struct seccomp_filter *prev;    /* owns a reference */
	volatile uint32_t refs;
	unsigned len;
	unsigned path_len;              /* cost of running this node and all older ones */
	int log;                        /* SECCOMP_FILTER_FLAG_LOG: what it refuses goes to the log */
	struct sock_filter insns[];
};

#define SECCOMP_MAX_PATH 32768      /* every filter runs on every syscall */

void seccomp_fork(process_t *child, process_t *parent)
{
	child->seccomp_mode   = parent->seccomp_mode;
	child->seccomp_filter = parent->seccomp_filter;
	if (child->seccomp_filter) atomic_fetch_add32(&child->seccomp_filter->refs, 1);
}

void seccomp_put(struct seccomp_filter *f)
{
	while (f && atomic_sub_fetch32(&f->refs, 1) == 0) {
		struct seccomp_filter *prev = f->prev;
		kfree(f);
		f = prev;
	}
}

static long seccomp_set_strict(process_t *p)
{
	if (p->seccomp_mode == 2) return -EINVAL;
	p->seccomp_mode = 1;
	return 0;
}

#define SECCOMP_FILTER_FLAG_TSYNC       1u
#define SECCOMP_FILTER_FLAG_LOG         2u
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW  4u    /* no seccomp-forced mitigation here: nothing to skip */
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH 16u

static int seccomp_is_ancestor(const struct seccomp_filter *a, const struct seccomp_filter *of)
{
	for (; of; of = of->prev)
		if (of == a) return 1;
	return 0;
}

/* TSYNC: a thread can take the caller's chain if it runs none, or one the
 * caller's already contains (Linux seccomp_can_sync_threads). */
static int seccomp_tsync_blocks(process_t *t, void *caller)
{
	const process_t *p = caller;
	if (t->seccomp_mode == 1) return 1;
	return t->seccomp_filter && !seccomp_is_ancestor(t->seccomp_filter, p->seccomp_filter);
}

/* The thread takes the caller's chain (and no_new_privs). Its old node is an
 * ancestor of the new one, so dropping that reference never frees it here. */
static int seccomp_tsync_one(process_t *t, void *caller)
{
	const process_t *p = caller;
	struct seccomp_filter *old = t->seccomp_filter;
	atomic_fetch_add32(&p->seccomp_filter->refs, 1);
	t->seccomp_filter = p->seccomp_filter;
	smp_wmb();
	t->seccomp_mode = 2;
	if (p->no_new_privs) t->no_new_privs = 1;
	if (old) atomic_sub_fetch32(&old->refs, 1);
	return 0;
}

/* Install a SECCOMP_MODE_FILTER program from a user sock_fprog {len, filter}.
 * With TSYNC a thread that cannot take it is reported by its TID (or ESRCH
 * with TSYNC_ESRCH), and nothing is installed. */
static long seccomp_install(process_t *p, uint64_t fprog_uptr, unsigned flags)
{
	struct sock_fprog_abi fp;   /* the ABI's layout (kernel/net/bpf.h) */
	if (copy_from_user(&fp, (void *)(uintptr_t)fprog_uptr, sizeof(fp)) != 0) return -EFAULT;
	if (fp.len == 0 || fp.len > 4096) return -EINVAL;
	if (p->seccomp_mode == 1) return -EINVAL;
	/* a filter could otherwise make a setuid program fail in ways it never handles */
	if (!p->no_new_privs && !capable_task(p, CAP_SYS_ADMIN)) return -EACCES;
	unsigned path_len = fp.len + 4 + (p->seccomp_filter ? p->seccomp_filter->path_len : 0);
	if (path_len > SECCOMP_MAX_PATH) return -ENOMEM;
	size_t sz = (size_t)fp.len * sizeof(struct sock_filter);
	struct seccomp_filter *flt = kmalloc(sizeof(*flt) + sz);
	if (!flt) return -ENOMEM;
	if (copy_from_user(flt->insns, (void *)(uintptr_t)fp.filter, sz) != 0) { kfree(flt); return -EFAULT; }
	long bad = seccomp_check(flt->insns, fp.len);
	if (bad) { kfree(flt); return bad; }
	flt->refs     = 1;
	flt->len      = fp.len;
	flt->path_len = path_len;
	flt->log      = (flags & SECCOMP_FILTER_FLAG_LOG) != 0;

	long ret = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	/* checked and applied under sched_lock: no clone or install slips in between */
	process_t *blk = (flags & SECCOMP_FILTER_FLAG_TSYNC)
	               ? proc_other_threads_locked(p, seccomp_tsync_blocks, p) : NULL;
	if (blk) {
		ret = (flags & SECCOMP_FILTER_FLAG_TSYNC_ESRCH) ? -3 : task_vpid(blk);
	} else {
		flt->prev = p->seccomp_filter;   /* takes over the task's reference */
		p->seccomp_filter = flt;
		smp_wmb();
		p->seccomp_mode = 2;
		if (flags & SECCOMP_FILTER_FLAG_TSYNC) proc_other_threads_locked(p, seccomp_tsync_one, p);
		flt = NULL;
	}
	spin_unlock_irq(&sched_lock, f);
	if (flt) kfree(flt);
	return ret;
}

/* SECCOMP_GET_ACTION_AVAIL: 0 when a filter can return the action and get what it
 * stands for. libseccomp asks before it builds a filter, and systemd's
 * SystemCallFilter= starts no service without KILL_PROCESS. USER_NOTIF can be
 * returned too, but nobody would hear it here: not available. */
static long seccomp_action_avail(uint64_t uptr)
{
	uint32_t act;
	if (copy_from_user(&act, (void *)(uintptr_t)uptr, sizeof act)) return -EFAULT;
	switch (act) {
	case SECCOMP_RET_KILL_PROCESS: case SECCOMP_RET_KILL_THREAD: case SECCOMP_RET_TRAP:
	case SECCOMP_RET_ERRNO: case SECCOMP_RET_TRACE: case SECCOMP_RET_LOG: case SECCOMP_RET_ALLOW:
		return 0;
	}
	return -EOPNOTSUPP;
}

static long sys_seccomp(unsigned int op, unsigned int flags, uint64_t args)
{
	process_t *p = task_current();
	const unsigned known = SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_SPEC_ALLOW |
	                       SECCOMP_FILTER_FLAG_LOG | SECCOMP_FILTER_FLAG_TSYNC_ESRCH;
	if (op == 0) return flags ? -22 : seccomp_set_strict(p);   /* SECCOMP_SET_MODE_STRICT */
	if (op == 1) {                                              /* SECCOMP_SET_MODE_FILTER */
		if (flags & ~known) return -EINVAL;   /* NEW_LISTENER: not here */
		return seccomp_install(p, args, flags);
	}
	if (op == 2) return flags ? -EINVAL : seccomp_action_avail(args);   /* SECCOMP_GET_ACTION_AVAIL */
	return -EINVAL;
}

/* a range's advice to the file's cache; end 0: to the end of the file */
static void file_cache_advise(vfs_file_t *f, uint64_t off, uint64_t end, int drop)
{
	if (f->inode->fops && f->inode->fops->cache_advise)
		f->inode->fops->cache_advise(f, off, end ? end : ~0ULL, drop);
}

/* WILLNEED fetches the range and DONTNEED gives its clean pages back; the other
 * advice changes nothing here. Checked as on Linux: a bad fd, a pipe, an
 * unknown advice or a negative length is an error. */
static long sys_fadvise64(int fd, int64_t off, int64_t len, int advice)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return -EBADF;
	long r = 0;
	if (f->inode && S_ISFIFO(f->inode->mode)) r = -ESPIPE;
	else if (advice < 0 || advice > 5 || len < 0) r = -EINVAL;   /* NORMAL..NOREUSE */
	else if ((advice == 3 || advice == 4) && off >= 0)           /* WILLNEED, DONTNEED */
		file_cache_advise(f, (uint64_t)off, len ? (uint64_t)off + (uint64_t)len : 0, advice == 4);
	fput(f);
	return r;
}

#define PR_GET_KEEPCAPS     7
#define PR_SET_KEEPCAPS     8
#define PR_CAP_AMBIENT     47
#define PR_CAPBSET_READ    23
#define PR_CAPBSET_DROP    24
#define PR_GET_SECUREBITS  27
#define PR_SET_SECUREBITS  28
#define PR_SET_TIMERSLACK  29
#define PR_GET_TIMERSLACK  30
#define CAP_LAST_CAP_NR    40

/* PR_CAP_AMBIENT, as on Linux: IS_SET 1, RAISE 2, LOWER 3, CLEAR_ALL 4.
 * A capability can be raised only while it is in both permitted and
 * inheritable; unused arguments must be zero. */
static long prctl_cap_ambient(process_t *p, uint64_t op, uint64_t cap, uint64_t a4, uint64_t a5)
{
	if (a4 || a5) return -EINVAL;
	if (op == 4) {   /* CLEAR_ALL */
		if (cap) return -EINVAL;
		p->cap_ambient = 0;
		return 0;
	}
	if (cap > CAP_LAST_CAP_NR) return -EINVAL;
	uint64_t bit = 1ULL << cap;
	switch (op) {
	case 1: return (p->cap_ambient & bit) ? 1 : 0;
	case 2:
		if (p->securebits & SECBIT_NO_CAP_AMBIENT_RAISE) return -EPERM;
		if (!(p->cap_permitted & bit) || !(p->cap_inheritable & bit)) return -EPERM;
		p->cap_ambient |= bit;
		return 0;
	case 3: p->cap_ambient &= ~bit; return 0;
	default: return -EINVAL;
	}
}

static long sys_prctl(int option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
	(void)arg3; (void)arg4; (void)arg5;
	process_t *p = task_current();
	switch (option) {
	case 0x52580010: /* PR_RANIX_UNAME_LINUX: arg2 1 = uname says Linux for this tree, 0 = Ranix */
		if (arg2 > 1) return -EINVAL;
		p->uname_linux = (int)arg2;
		return 0;
	case 0x52580011: /* PR_RANIX_GET_UNAME_LINUX */
		return p->uname_linux;
	case 0x52580020: return swap_test_hook_set(arg2);   /* PR_RANIX_TEST_HOOK, test kernels only */
	case PR_SET_NAME: {
		char name[16];
		if (strncpy_from_user(name, (const void *)(uintptr_t)arg2, 16) < 0) return -EFAULT;
		name[15] = '\0';
		proc_set_comm(p, name);
		return 0;
	}
	case PR_GET_NAME: {
		char name[16];
		memset(name, 0, sizeof(name));
		int len = 0;
		while (p->name[len] && len < 15) { name[len] = p->name[len]; len++; }
		return copy_to_user((void *)(uintptr_t)arg2, name, 16) ? -14 : 0;
	}
	case PR_SET_DUMPABLE:
		if (arg2 > 1) return -EINVAL;
		task_set_dumpable(p, (int)arg2);   /* the whole address space's, as Linux */
		return 0;
	case PR_GET_DUMPABLE:
		return task_dumpable(p);
	case PR_SET_SECCOMP:
		if (arg2 == 1) return seccomp_set_strict(p);
		if (arg2 == 2) return seccomp_install(p, arg3, 0);  /* FILTER, arg3=sock_fprog */
		return -EINVAL;
	case PR_GET_SECCOMP:
		return p->seccomp_mode;
	case 65: /* PR_SET_MDWE: arg2 bit 0 = refuse W+X; one way, as on Linux */
		if (arg2 & ~1UL) return -EINVAL;
		if (p->mdwe && !(arg2 & 1)) return -EPERM;
		p->mdwe = arg2 & 1;
		return 0;
	case 66: /* PR_GET_MDWE */
		return p->mdwe;
	case 38: /* PR_SET_NO_NEW_PRIVS */
		if (arg2 != 1 || arg3 || arg4 || arg5) return -EINVAL;
		p->no_new_privs = 1;
		return 0;
	case 39: /* PR_GET_NO_NEW_PRIVS: no arguments, as Linux (LTP prctl02) */
		if (arg2 || arg3 || arg4 || arg5) return -EINVAL;
		return p->no_new_privs;
	case 1:  /* PR_SET_PDEATHSIG */
		if (arg2 > 64) return -EINVAL;
		p->pdeathsig = (int)arg2;
		return 0;
	case 2:  /* PR_GET_PDEATHSIG */
		return copy_to_user((void *)(uintptr_t)arg2, &p->pdeathsig, sizeof(int)) == 0 ? 0 : -14;
	case PR_RANIX_ASESS_ID:
		return (long)asess_id_of(p);
	case PR_SET_TIMERSLACK:
		p->timer_slack = arg2 ? arg2 : p->timer_slack_default;
		return 0;
	case PR_GET_TIMERSLACK: {
		uint64_t v = p->timer_slack ? p->timer_slack : p->timer_slack_default;
		return (long)(v ? v : 50000);
	}
	case PR_GET_KEEPCAPS:
		return (p->securebits & SECBIT_KEEP_CAPS) != 0;
	case PR_SET_KEEPCAPS:   /* the KEEP_CAPS securebit, unless it is locked */
		if (arg2 > 1) return -EINVAL;
		if (p->securebits & SECBIT_KEEP_CAPS_LOCKED) return -EPERM;
		if (arg2) p->securebits |= SECBIT_KEEP_CAPS;
		else      p->securebits &= ~SECBIT_KEEP_CAPS;
		return 0;
	case PR_CAP_AMBIENT:
		return prctl_cap_ambient(p, arg2, arg3, arg4, arg5);
	case PR_CAPBSET_READ:
		return arg2 > CAP_LAST_CAP_NR ? -EINVAL : !(p->cap_bset_dropped & (1ULL << arg2));
	case PR_CAPBSET_DROP:   /* the bounding set: what an exec as root may gain (LTP capset02) */
		if (arg2 > CAP_LAST_CAP_NR) return -EINVAL;
		/* in its own user namespace, as Linux (PrivateUsers=yes units) */
		if (!ns_capable_task(p, p->user_ns, CAP_SETPCAP)) return -EPERM;
		p->cap_bset_dropped |= 1ULL << arg2;
		return 0;
	case 36: { /* PR_SET_CHILD_SUBREAPER: the flag is the thread group's, kept on its leader */
		uint64_t sf = spin_lock_irq(&sched_lock);
		process_t *lead = task_peek_locked((int)p->tgid);
		if (!lead) lead = p;
		lead->child_subreaper = arg2 != 0;
		spin_unlock_irq(&sched_lock, sf);
		return 0;
	}
	case 37: { /* PR_GET_CHILD_SUBREAPER */
		uint64_t sf = spin_lock_irq(&sched_lock);
		process_t *lead = task_peek_locked((int)p->tgid);
		if (!lead) lead = p;
		int v = lead->child_subreaper;
		spin_unlock_irq(&sched_lock, sf);
		return copy_to_user((void *)(uintptr_t)arg2, &v, sizeof(int)) ? -EFAULT : 0;
	}
	case PR_GET_SECUREBITS:
		return (long)p->securebits;
	case PR_SET_SECUREBITS: {   /* as Linux cap_task_prctl: every refusal is EPERM */
		uint32_t old = p->securebits;
		if ((((old & SECURE_ALL_LOCKS) >> 1) & (old ^ (uint32_t)arg2)) ||   /* a locked flag changes */
		    (old & SECURE_ALL_LOCKS & ~(uint32_t)arg2) ||                   /* a lock is released */
		    (arg2 & ~(unsigned long)(SECURE_ALL_LOCKS | SECURE_ALL_BITS)) ||
		    !ns_capable_task(p, p->user_ns, CAP_SETPCAP))   /* its own namespace's, as Linux */
			return -EPERM;
		p->securebits = (uint32_t)arg2;
		return 0;
	}
	default:
		return -EINVAL;   /* unhandled option (do not claim success) */
	}
}

/* membarrier(2). QUERY returns the supported-command bitmask; GLOBAL and the
 * PRIVATE/GLOBAL _EXPEDITED commands run a real cross-CPU full barrier via the
 * IPI broadcast (an interrupt return serializes the core, so SYNC_CORE is the
 * same barrier). As Linux, a PRIVATE_EXPEDITED command needs its REGISTER_ one
 * first (EPERM otherwise; LTP membarrier01 case 3 got success), the
 * registration belongs to the address space, and GET_REGISTRATIONS reads it. */
#define MEMBARRIER_CMD_QUERY                       0
#define MEMBARRIER_CMD_GLOBAL                      (1 << 0)
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED            (1 << 1)
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED   (1 << 2)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED           (1 << 3)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED  (1 << 4)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE (1 << 5)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE (1 << 6)
#define MEMBARRIER_CMD_GET_REGISTRATIONS           (1 << 9)
static long sys_membarrier(int cmd, unsigned int flags)
{
	if (flags) return -EINVAL;
	vm_space_t *vs = task_current()->vm;
	switch (cmd) {
	case MEMBARRIER_CMD_QUERY:
		return MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_GLOBAL_EXPEDITED |
		       MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED |
		       MEMBARRIER_CMD_PRIVATE_EXPEDITED |
		       MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED |
		       MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE |
		       MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE |
		       MEMBARRIER_CMD_GET_REGISTRATIONS;
	case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
		__atomic_fetch_or(&vs->membarrier_reg, (uint32_t)cmd, __ATOMIC_SEQ_CST);
		return 0;
	case MEMBARRIER_CMD_GET_REGISTRATIONS:
		return (long)__atomic_load_n(&vs->membarrier_reg, __ATOMIC_SEQ_CST);
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
		/* the REGISTER_ command is the one bit above */
		if (!(__atomic_load_n(&vs->membarrier_reg, __ATOMIC_SEQ_CST) & ((uint32_t)cmd << 1)))
			return -EPERM;
		smp_membarrier();
		return 0;
	case MEMBARRIER_CMD_GLOBAL:
	case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
		smp_membarrier();
		return 0;
	default:
		return -EINVAL;
	}
}

/* GRND_NONBLOCK=1 GRND_RANDOM=2 GRND_INSECURE=4 */
static long sys_getrandom(void *buf, size_t len, unsigned int flags)
{
	if (flags & ~0x7u) return -EINVAL;   /* unknown flag */
	if (!access_ok(buf, len)) return -EFAULT;
	/* the DRBG is seeded at boot, so GRND_RANDOM never blocks here. */
	for (size_t i = 0; i < len; ) {
		uint8_t kb[256];
		size_t chunk = len - i < sizeof(kb) ? len - i : sizeof(kb);
		csprng_bytes(kb, chunk);
		if (copy_to_user((uint8_t *)buf + i, kb, chunk) != 0) return -EFAULT;
		i += chunk;
	}
	return (long)len;
}

typedef struct {
	uint32_t stx_mask;
	uint32_t stx_blksize;
	uint64_t stx_attributes;
	uint32_t stx_nlink;
	uint32_t stx_uid;
	uint32_t stx_gid;
	uint16_t stx_mode;
	uint16_t __pad1;
	uint64_t stx_ino;
	uint64_t stx_size;
	uint64_t stx_blocks;
	uint64_t stx_attributes_mask;
	int64_t  stx_atime_sec; uint32_t stx_atime_nsec; int32_t _a;
	int64_t  stx_btime_sec; uint32_t stx_btime_nsec; int32_t _b;
	int64_t  stx_ctime_sec; uint32_t stx_ctime_nsec; int32_t _c;
	int64_t  stx_mtime_sec; uint32_t stx_mtime_nsec; int32_t _m;
	uint32_t stx_rdev_major;
	uint32_t stx_rdev_minor;
	uint32_t stx_dev_major;
	uint32_t stx_dev_minor;
	uint64_t stx_mnt_id;            /* 0x90 */
	uint32_t stx_dio_mem_align;
	uint32_t stx_dio_offset_align;
	uint8_t  stx_spare[0x100 - 0xa0];   /* subvol, atomic writes, spare: zero */
} linux_statx_t;   /* Linux's whole struct statx, 256 bytes, all written as Linux writes it */

#define STATX_DIOALIGN 0x2000
#define STATX_MNT_ID   0x1000   /* the mount, by mountinfo ID */
#define STATX_MNT_ID_UNIQUE 0x4000   /* the mount, by the 64-bit ID statmount and listmount use */
#define STATX_ATTR_MOUNT_ROOT 0x2000

/* A block device's direct-I/O alignment for statx, as Linux's bdev_statx: memory
 * to dma_alignment + 1 (512), offsets to the logical block. 0: not a known disk. */
static int bdev_dio_align(uint64_t rdev, uint32_t *mem, uint32_t *off)
{
	int n = block_device_count();
	for (int i = 0; i < n; i++) {
		block_device_t *b = block_device_get(i);
		if (!b || !b->devno || b->devno != (uint32_t)rdev) continue;
		*mem = 512;
		*off = b->lba_size ? b->lba_size : 512;
		return 1;
	}
	return 0;
}

static long sys_statx(int dirfd, const char *path, int flags, unsigned int mask, linux_statx_t *buf)
{
	/* as Linux's do_statx: flags beyond SYMLINK_NOFOLLOW (0x100), NO_AUTOMOUNT
	 * (0x800), EMPTY_PATH (0x1000) and the sync type (0x6000, of which both
	 * bits at once mean nothing), or the reserved mask bit, are EINVAL (LTP
	 * statx03); any other mask is a wish list, answered with what there is */
	if (flags & ~(0x100 | 0x800 | 0x1000 | 0x6000)) return -EINVAL;
	if ((flags & 0x6000) == 0x6000) return -EINVAL;
	if (mask & 0x80000000u) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	vfs_stat_t ks = {0};   /* a filesystem need not fill all of it; it reaches sx */
	int mnt_root = 0;      /* STATX_ATTR_MOUNT_ROOT */
	uint32_t mnt_id = 0;   /* stx_mnt_id: the mountinfo ID; systemd tells mounts apart by it */

	if (flags & AT_EMPTY_PATH) {
		char tmp[2];
		if (strncpy_from_user(tmp, path, 2) >= 0 && tmp[0] == '\0') {
			process_t *p = task_current();
			vfs_file_t *f = (p && p->fds) ? fget_raw(p->fds, dirfd) : NULL;   /* held, as fstat */
			if (!f || !f->inode) { if (f) fput(f); return -EBADF; }
			vfs_inode_getattr(f->inode, &ks);   /* as fstat: the filesystem's times too */
			ks.sdev = f->sdev;
			mnt_root = vfs_file_mount_root(f, &mnt_id);
			fput(f);
			goto fill;
		}
	}
	{
		int slash;
		int r = resolve_path_slash(kp, dirfd, path, &slash);
		if (r) return r;
		int sr = ((flags & AT_SYMLINK_NOFOLLOW) && !slash) ? vfs_lstat(kp, &ks) : vfs_stat(kp, &ks);
		if (sr < 0) return -ENOENT;
		if (slash && !S_ISDIR(ks.mode)) return -ENOTDIR;
		/* a link not followed is no mount's root; its mount is its directory's */
		if (!S_ISLNK(ks.mode)) {
			mnt_root = vfs_path_mount_root(kp, &mnt_id) == 1;
		} else {
			char *cut = strrchr(kp, '/');
			if (cut == kp) { vfs_path_mount_root("/", &mnt_id); }
			else if (cut) { *cut = '\0'; vfs_path_mount_root(kp, &mnt_id); *cut = '/'; }
		}
	}
fill:;

	linux_statx_t sx;
	memset(&sx, 0, sizeof(sx));
	sx.stx_mask       = 0x7FF;
	sx.stx_blksize    = vfs_stat_blksize(&ks);
	/* STATX_ATTR_MOUNT_ROOT (Linux 5.8): systemd asks it whether a path is a
	 * mount point before it mounts a private /run or /tmp there; without it
	 * the fallbacks found /run under a bind of "/" no mount point and covered
	 * the real /run, the staging directory inside it with it */
	sx.stx_attributes = ks.attributes | (mnt_root ? STATX_ATTR_MOUNT_ROOT : 0);
	sx.stx_attributes_mask = ks.attributes_mask | STATX_ATTR_MOUNT_ROOT;
	/* asked for, the unique ID takes the field's place, as Linux */
	if (mnt_id && (mask & STATX_MNT_ID_UNIQUE)) {
		sx.stx_mask |= STATX_MNT_ID_UNIQUE;
		sx.stx_mnt_id = MNT_UNIQUE_ID_OFFSET + mnt_id;
	} else if (mnt_id) { sx.stx_mask |= STATX_MNT_ID; sx.stx_mnt_id = mnt_id; }
	sx.stx_nlink      = vfs_stat_nlink(&ks);
	sx.stx_uid        = from_kuid(current_user_ns(), ks.uid);   /* as the caller's namespace names it */
	sx.stx_gid        = from_kgid(current_user_ns(), ks.gid);
	sx.stx_mode       = (uint16_t)ks.mode;
	sx.stx_ino        = ks.ino;
	sx.stx_size       = (uint64_t)ks.size;
	sx.stx_blocks     = vfs_stat_blocks(&ks);
	sx.stx_dev_major  = sdev_major(ks.sdev);
	sx.stx_dev_minor  = ks.sdev ? sdev_minor(ks.sdev) : 1;
	/* the device number as new_encode_dev lays it out: a minor past 255
	 * (/dev/pts/300) keeps its high bits above the major */
	sx.stx_rdev_major = (uint32_t)(((uint64_t)ks.rdev & 0xfff00) >> 8);
	sx.stx_rdev_minor = (uint32_t)(((uint64_t)ks.rdev & 0xff) | (((uint64_t)ks.rdev >> 12) & 0xfff00));
	/* a file on a disk takes O_DIRECT as its disk does (Linux ext4, xfs) */
	uint64_t dio_dev = S_ISBLK(ks.mode) ? ks.rdev : S_ISREG(ks.mode) && ks.sdev ? sdev_encode(ks.sdev) : 0;
	if ((mask & STATX_DIOALIGN) && dio_dev &&
	    bdev_dio_align(dio_dev, &sx.stx_dio_mem_align, &sx.stx_dio_offset_align))
		sx.stx_mask |= STATX_DIOALIGN;
	sx.stx_atime_sec = ks.atime; sx.stx_atime_nsec = ks.atime_nsec;
	sx.stx_mtime_sec = ks.mtime; sx.stx_mtime_nsec = ks.mtime_nsec;
	sx.stx_ctime_sec = ks.ctime; sx.stx_ctime_nsec = ks.ctime_nsec;
	sx.stx_btime_sec = ks.ctime; sx.stx_btime_nsec = ks.ctime_nsec;
	return copy_to_user(buf, &sx, sizeof(sx)) ? -14 : 0;
}

