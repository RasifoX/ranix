/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The new mount API, as Linux 5.2+ has it: fsopen, fsconfig, fsmount,
 * move_mount, open_tree, fspick (428-433) and mount_setattr (442). systemd 258
 * and later set up every service's credentials with it and keep no mount(2)
 * fallback, so Arch's journald, tmpfiles and sysusers failed (243/CREDENTIALS).
 *
 * A filesystem context (fsopen, fspick) is an fd holding a type, options and,
 * once made, the mount. fsmount turns a made one into a detached mount and an
 * O_PATH fd on its root; move_mount puts that in the mount table. The
 * detached mounts themselves are kernel/vfs.c's (vfs_mount_new_detached and
 * the rest). Ranix keeps no peer groups (see mount(2)'s MS_PROPAGATION), so
 * MOVE_MOUNT_SET_GROUP is EINVAL and a propagation type is taken as private.
 * Included from kernel/syscall.c.
 */

#define FSOPEN_CLOEXEC          0x1
#define FSCONFIG_SET_FLAG       0
#define FSCONFIG_SET_STRING     1
#define FSCONFIG_SET_BINARY     2
#define FSCONFIG_SET_PATH       3
#define FSCONFIG_SET_PATH_EMPTY 4
#define FSCONFIG_SET_FD         5
#define FSCONFIG_CMD_CREATE     6
#define FSCONFIG_CMD_RECONFIGURE 7
#define FSCONFIG_CMD_CREATE_EXCL 8
#define FSMOUNT_CLOEXEC         0x1
#define MOUNT_ATTR_RDONLY       0x00000001
#define MOUNT_ATTR_NOSUID       0x00000002
#define MOUNT_ATTR_NODEV        0x00000004
#define MOUNT_ATTR_NOEXEC       0x00000008
#define MOUNT_ATTR__ATIME       0x00000070
#define MOUNT_ATTR_RELATIME     0x00000000
#define MOUNT_ATTR_NOATIME      0x00000010
#define MOUNT_ATTR_STRICTATIME  0x00000020
#define MOUNT_ATTR_NODIRATIME   0x00000080
#define MOUNT_ATTR_IDMAP        0x00100000
#define MOUNT_ATTR_NOSYMFOLLOW  0x00200000
#define MOUNT_ATTR_ALL          (MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC | \
                                 MOUNT_ATTR__ATIME | MOUNT_ATTR_NODIRATIME | MOUNT_ATTR_IDMAP | MOUNT_ATTR_NOSYMFOLLOW)
#define MOVE_MOUNT_F_SYMLINKS   0x00000001
#define MOVE_MOUNT_F_AUTOMOUNTS 0x00000002
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#define MOVE_MOUNT_T_SYMLINKS   0x00000010
#define MOVE_MOUNT_T_AUTOMOUNTS 0x00000020
#define MOVE_MOUNT_T_EMPTY_PATH 0x00000040
#define MOVE_MOUNT_SET_GROUP    0x00000100
#define MOVE_MOUNT_BENEATH      0x00000200
#define MOVE_MOUNT__MASK        0x00000377
#define OPEN_TREE_CLONE         0x1
#define OPEN_TREE_CLOEXEC       O_CLOEXEC
#define FSPICK_CLOEXEC          0x1
#define FSPICK_SYMLINK_NOFOLLOW 0x2
#define FSPICK_NO_AUTOMOUNT     0x4
#define FSPICK_EMPTY_PATH       0x8
#define AT_RECURSIVE_           0x8000
#define AT_NO_AUTOMOUNT_        0x800
#define MOUNT_ATTR_SIZE_VER0    32

/* a filesystem context: what fsopen (or fspick) gives */
typedef struct {
	mutex_t      lock;           /* one command at a time, as Linux's fc->uapi_mutex */
	char         fstype[32];
	char         source[128];
	char         opts[256];      /* the options as mount(2)'s data string: "size=1M,mode=0700" */
	size_t       optlen;
	int          ro;             /* "ro" 1, "rw" -1, neither 0 */
	vfs_mount_t *m;              /* made (CMD_CREATE) or picked (fspick), held */
	int          picked, mounted;
} fs_ctx_t;

static int fsctx_close(vfs_file_t *f)
{
	fs_ctx_t *c = f->inode ? f->inode->priv : NULL;
	if (!c) return 0;
	f->inode->priv = NULL;
	if (c->m) vfs_mount_ctx_put(c->m);
	kfree(c);
	return 0;
}

/* Linux hands back the context's messages here; Ranix keeps none */
static ssize_t fsctx_read(vfs_file_t *f, void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return -ENODATA;
}

static vfs_fops_t fsctx_fops = { .no_poll = 1, .close = fsctx_close, .read = fsctx_read, .anon_name = "[fscontext]" };

static int fsctx_fd(fs_ctx_t *c, int cloexec)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return -ENOMEM;
	memset(in, 0, sizeof(*in));
	in->fops     = &fsctx_fops;
	in->priv     = c;
	in->refcount = 1;
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) { kfree(in); return -ENOMEM; }
	memset(f, 0, sizeof(*f));
	f->inode = in;
	f->flags = O_RDWR;
	int fd = fd_alloc(task_current()->fds, f);
	if (fd < 0) { kfree(f); kfree(in); return fd == -1 ? -ENOMEM : fd; }
	fd_set_cloexec(task_current()->fds, fd, cloexec);
	return fd;
}

/* the context behind fd, held by the file (fput when done); NULL: not one (EINVAL) */
static fs_ctx_t *fsctx_get(int fd, vfs_file_t **fp)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	*fp = f;
	if (!f) return NULL;
	if (!f->inode || f->inode->fops != &fsctx_fops || !f->inode->priv) return NULL;
	return f->inode->priv;
}

static int mount_api_allowed(void)
{
	process_t *p = task_current();
	if (!capable_task(p, CAP_SYS_ADMIN)) return -EPERM;
	if (p->landlock) return -EPERM;   /* Landlock: as mount(2) */
	return 0;
}

static int fstype_is_block(const char *t)
{
	static const char *const bl[] = { "ext2", "ext3", "ext4", "vfat", "fat", "msdos", "exfat", "iso9660", "iso", "ntfs" };
	for (unsigned i = 0; i < sizeof bl / sizeof bl[0]; i++)
		if (!strcmp(t, bl[i])) return 1;
	return 0;
}

static long sys_fsopen(const char *ufsname, unsigned int flags)
{
	if (flags & ~FSOPEN_CLOEXEC) return -EINVAL;
	int ar = mount_api_allowed();
	if (ar) return ar;
	char name[32];
	long n = strncpy_from_user(name, ufsname, sizeof name);
	if (n < 0) return -EFAULT;
	if (n >= (long)sizeof name) return -ENODEV;
	if (!vfs_fstype_known(name)) return -ENODEV;
	fs_ctx_t *c = kmalloc(sizeof(*c));
	if (!c) return -ENOMEM;
	memset(c, 0, sizeof(*c));
	static const mutex_t unlocked = MUTEX_INIT;
	c->lock = unlocked;
	memcpy(c->fstype, name, (size_t)n + 1);
	memcpy(c->source, "none", 5);
	int fd = fsctx_fd(c, flags & FSOPEN_CLOEXEC);
	if (fd < 0) kfree(c);
	return fd;
}

/* "key" or "key=value" onto the options, as mount(2)'s data would carry it */
static int fsctx_add_opt(fs_ctx_t *c, const char *key, const char *val)
{
	size_t kl = strlen(key), vl = val ? strlen(val) : 0;
	size_t need = (c->optlen ? 1 : 0) + kl + (val ? 1 + vl : 0);
	if (c->optlen + need >= sizeof c->opts) return -EINVAL;
	if (c->optlen) c->opts[c->optlen++] = ',';
	memcpy(c->opts + c->optlen, key, kl); c->optlen += kl;
	if (val) { c->opts[c->optlen++] = '='; memcpy(c->opts + c->optlen, val, vl); c->optlen += vl; }
	c->opts[c->optlen] = '\0';
	return 0;
}

/* CMD_CREATE: the filesystem made, detached, held by the context */
static int fsctx_create(fs_ctx_t *c)
{
	if (c->m || c->picked) return -EBUSY;
	unsigned long fl = c->ro > 0 ? MS_RDONLY : 0;
	void *data = c->optlen ? c->opts : NULL;
	if (fstype_is_block(c->fstype)) {
		/* the source names the device, as mount(2): by its /dev name */
		const char *name = c->source;
		for (const char *p = c->source; *p; p++)
			if (*p == '/') name = p + 1;
		block_device_t *bd = block_device_find(name);
		if (!bd || bd->kernel_only) return -ENOENT;
		if (bd->ro_user && !(fl & MS_RDONLY)) return -EACCES;
		data = bd;
	}
	int err = -EINVAL;
	vfs_mount_t *m = vfs_mount_new_detached(c->fstype, data, mnt_flags_of(fl), c->source, &err);
	if (!m) return err;
	vfs_mount_hold(m);
	vfs_mount_ctx_hold(m);
	c->m = m;
	return 0;
}

/* CMD_RECONFIGURE: what a context changes of a made or picked mount, its
 * read-only state ("ro"/"rw"); the filesystem's own options stay as made */
static int fsctx_reconfigure(fs_ctx_t *c)
{
	if (!c->m || (!c->mounted && !c->picked)) return -EBUSY;
	int r = 0;
	if (c->ro > 0) r = vfs_mount_set_flags(c->m, MS_RDONLY, 0);
	else if (c->ro < 0) r = vfs_mount_set_flags(c->m, 0, MS_RDONLY);
	return r;
}

static long sys_fsconfig(int fd, unsigned int cmd, const char *ukey, const void *uval, int aux)
{
	char key[64], val[128];
	int hk = 0, hv = 0;
	if (ukey) {
		long n = strncpy_from_user(key, ukey, sizeof key);
		if (n < 0) return -EFAULT;
		if (n >= (long)sizeof key) return -EINVAL;
		hk = 1;
	}
	switch (cmd) {   /* each command's arguments, as Linux's fsconfig checks them */
	case FSCONFIG_SET_FLAG:
		if (!hk || uval || aux) return -EINVAL;
		break;
	case FSCONFIG_SET_STRING: {
		if (!hk || !uval || aux) return -EINVAL;
		long n = strncpy_from_user(val, uval, sizeof val);
		if (n < 0) return -EFAULT;
		if (n >= (long)sizeof val) return -EINVAL;
		hv = 1;
		break;
	}
	case FSCONFIG_SET_BINARY: case FSCONFIG_SET_PATH: case FSCONFIG_SET_PATH_EMPTY: case FSCONFIG_SET_FD:
		if (!hk) return -EINVAL;
		break;
	case FSCONFIG_CMD_CREATE: case FSCONFIG_CMD_CREATE_EXCL: case FSCONFIG_CMD_RECONFIGURE:
		if (hk || uval || aux) return -EINVAL;
		break;
	default:
		return -EOPNOTSUPP;
	}
	vfs_file_t *f;
	fs_ctx_t *c = fsctx_get(fd, &f);
	if (!f) return -EBADF;
	long r = 0;
	if (!c) { fput(f); return -EINVAL; }
	mutex_lock(&c->lock);
	if (cmd == FSCONFIG_CMD_CREATE || cmd == FSCONFIG_CMD_CREATE_EXCL) r = fsctx_create(c);
	else if (cmd == FSCONFIG_CMD_RECONFIGURE) r = fsctx_reconfigure(c), c->ro = 0;
	else if (cmd != FSCONFIG_SET_FLAG && cmd != FSCONFIG_SET_STRING) r = -EINVAL;   /* no parameter here takes one */
	else if (!strcmp(key, "source")) {
		if (!hv) r = -EINVAL;
		else if (c->m && !c->picked) r = -EBUSY;
		else { size_t l = strlen(val); if (l >= sizeof c->source) l = sizeof c->source - 1; memcpy(c->source, val, l); c->source[l] = 0; }
	} else if (!strcmp(key, "ro") || !strcmp(key, "rw")) {
		if (hv) r = -EINVAL;
		else c->ro = key[1] == 'o' ? 1 : -1;
	} else if (!strcmp(key, "sync") || !strcmp(key, "async") || !strcmp(key, "dirsync") ||
	           !strcmp(key, "lazytime") || !strcmp(key, "nolazytime") || !strcmp(key, "silent")) {
		if (hv) r = -EINVAL;   /* superblock flags with nothing to change here: writes are as Ranix does them */
	} else if (c->m) {
		r = -EBUSY;            /* made already: only ro/rw reach it (fsctx_reconfigure) */
	} else {
		r = fsctx_add_opt(c, key, hv ? val : NULL);
	}
	mutex_unlock(&c->lock);
	fput(f);
	return r;
}

/* mount attributes to MS_* mount flags; -EINVAL for a mix Linux refuses */
static long attr_to_ms(uint64_t attr, unsigned long *ms)
{
	if (attr & ~(uint64_t)MOUNT_ATTR_ALL) return -EINVAL;
	if (attr & MOUNT_ATTR_IDMAP) return -EINVAL;   /* no idmapped mounts here */
	uint64_t at = attr & MOUNT_ATTR__ATIME;
	if (at != MOUNT_ATTR_RELATIME && at != MOUNT_ATTR_NOATIME && at != MOUNT_ATTR_STRICTATIME) return -EINVAL;
	unsigned long f = 0;
	if (attr & MOUNT_ATTR_RDONLY)      f |= MS_RDONLY;
	if (attr & MOUNT_ATTR_NOSUID)      f |= MS_NOSUID;
	if (attr & MOUNT_ATTR_NODEV)       f |= MS_NODEV;
	if (attr & MOUNT_ATTR_NOEXEC)      f |= MS_NOEXEC;
	if (attr & MOUNT_ATTR_NODIRATIME)  f |= MS_NODIRATIME;
	if (attr & MOUNT_ATTR_NOSYMFOLLOW) f |= MS_NOSYMFOLLOW;
	f |= at == MOUNT_ATTR_NOATIME ? MS_NOATIME : at == MOUNT_ATTR_STRICTATIME ? MS_STRICTATIME : MS_RELATIME;
	*ms = f;
	return 0;
}

static long sys_fsmount(int fsfd, unsigned int flags, unsigned int attr_flags)
{
	if (flags & ~FSMOUNT_CLOEXEC) return -EINVAL;
	unsigned long ms;
	long r = attr_to_ms(attr_flags, &ms);
	if (r) return r;
	int ar = mount_api_allowed();
	if (ar) return ar;
	vfs_file_t *f;
	fs_ctx_t *c = fsctx_get(fsfd, &f);
	if (!f) return -EBADF;
	if (!c) { fput(f); return -EINVAL; }
	mutex_lock(&c->lock);
	if (c->picked || c->mounted) r = -EBUSY;
	else if (!c->m) r = -EINVAL;   /* nothing made yet */
	else {
		if (c->m->flags & MS_RDONLY) ms |= MS_RDONLY;   /* a read-only filesystem stays so */
		r = vfs_mount_set_flags(c->m, ms, ~0UL);
		if (!r) r = vfs_mount_fd(c->m, flags & FSMOUNT_CLOEXEC);
		if (r >= 0) c->mounted = 1;
	}
	mutex_unlock(&c->lock);
	fput(f);
	return r;
}

/* A path argument with its *at flags, absolute in out (PATH_MAX); empty with
 * AT_EMPTY_PATH: dfd's own path (a directory or an O_PATH file) */
static long mountapi_path(int dfd, const char *upath, int empty_ok, char *out)
{
	if (empty_ok) {
		char c0 = 1;
		if (upath && strncpy_from_user(&c0, upath, 1) < 0) return -EFAULT;
		if (!upath || c0 == '\0') {
			vfs_file_t *f = fget_raw(task_current()->fds, dfd);   /* O_PATH files too */
			if (!f) return -EBADF;
			long r = f->path[0] == '/' ? 0 : -EINVAL;
			if (!r) memcpy(out, f->path, strlen(f->path) + 1);
			fput(f);
			return r;
		}
	}
	return resolve_path(out, dfd, upath);
}

/* With AT_EMPTY_PATH and "": the mount dfd's file is the root of (attached or
 * detached), held; NULL when dfd names no mount root or no empty path was
 * given. A detached mount's fd has path "/": by its path it would name the
 * caller's root, and systemd's mount_setattr(fd, "", NOEXEC) on its
 * credentials mount made the whole system unable to run a program. */
static vfs_mount_t *mountapi_fd_mount(int dfd, const char *upath, int empty_ok, long *err)
{
	*err = 0;
	if (!empty_ok) return NULL;
	char c0 = 1;
	if (upath && strncpy_from_user(&c0, upath, 1) < 0) { *err = -EFAULT; return NULL; }
	if (upath && c0) return NULL;
	vfs_file_t *f = fget_raw(task_current()->fds, dfd);
	if (!f) { *err = -EBADF; return NULL; }
	vfs_mount_t *m = f->mnt;
	if (m && m->root && m->root->inode == f->inode && !m->gone) vfs_mount_hold(m);
	else m = NULL;
	fput(f);
	return m;
}

static long sys_move_mount(int from_dfd, const char *from_path, int to_dfd, const char *to_path, unsigned int flags)
{
	if (flags & ~MOVE_MOUNT__MASK) return -EINVAL;
	if (flags & (MOVE_MOUNT_SET_GROUP | MOVE_MOUNT_BENEATH)) return -EINVAL;   /* no peer groups; no beneath */
	int ar = mount_api_allowed();
	if (ar) return ar;
	char *buf = kmalloc(2 * PATH_MAX);
	if (!buf) return -ENOMEM;
	char *ksrc = buf, *kdst = buf + PATH_MAX;
	long r = mountapi_path(to_dfd, to_path, flags & MOVE_MOUNT_T_EMPTY_PATH, kdst);
	if (!r) {   /* the mount point by its real path, as mount(2) records it */
		PATHBUF(real);
		if (real && vfs_real_path(kdst, real) == 0) memcpy(kdst, real, strlen(real) + 1);
	}
	/* from a detached mount's fd (fsmount, open_tree CLONE): it goes into the table */
	vfs_file_t *ff = NULL;
	char c0 = 1;
	if (!r && (flags & MOVE_MOUNT_F_EMPTY_PATH) && (!from_path || (strncpy_from_user(&c0, from_path, 1) >= 0 && !c0)))
		ff = fget_raw(task_current()->fds, from_dfd);   /* fsmount's fd is O_PATH */
	int fd_is_root = ff && ff->mnt && ff->mnt->root && ff->mnt->root->inode == ff->inode;
	if (!r && fd_is_root && ff->mnt->detached) {
		r = vfs_mount_attach(ff->mnt, kdst);
	} else if (!r && fd_is_root && !ff->mnt->gone && ff->mnt->mnt_path[0] == '/') {
		r = vfs_move_mount(ff->mnt->mnt_path, kdst);   /* the fd's mount, wherever it is now */
	} else if (!r) {
		/* an attached mount by its path (or its fd's): as mount(MS_MOVE) */
		r = mountapi_path(from_dfd, from_path, flags & MOVE_MOUNT_F_EMPTY_PATH, ksrc);
		if (!r) r = vfs_move_mount(ksrc, kdst);
	}
	if (ff) fput(ff);
	kfree(buf);
	return r;
}

static long sys_open_tree(int dfd, const char *upath, unsigned int flags)
{
	unsigned int ok = OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_EMPTY_PATH | AT_NO_AUTOMOUNT_ |
	                  AT_SYMLINK_NOFOLLOW | AT_RECURSIVE_;
	if (flags & ~ok) return -EINVAL;
	if ((flags & AT_RECURSIVE_) && !(flags & OPEN_TREE_CLONE)) return -EINVAL;
	int cloexec = (flags & OPEN_TREE_CLOEXEC) != 0;
	long r;
	vfs_mount_t *fm = mountapi_fd_mount(dfd, upath, flags & AT_EMPTY_PATH, &r);
	if (r) return r;
	if (fm) {   /* a mount's root by its fd: that mount, not the path "/" */
		if (!(flags & OPEN_TREE_CLONE)) { r = vfs_mount_fd(fm, cloexec); vfs_mount_put(fm); return r; }
		int ar = mount_api_allowed();
		vfs_mount_t *m = ar ? NULL : vfs_mount_clone_detached_at(fm->root, fm->flags);
		vfs_mount_put(fm);
		if (ar) return ar;
		if (!m) return -ENOMEM;
		vfs_mount_hold(m);
		r = vfs_mount_fd(m, cloexec);
		vfs_mount_put(m);
		return r;
	}
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	r = mountapi_path(dfd, upath, flags & AT_EMPTY_PATH, kp);
	if (r) return r;
	if (!(flags & OPEN_TREE_CLONE))   /* an O_PATH file on it, as openat */
		return vfs_open(kp, O_PATH | (cloexec ? O_CLOEXEC : 0) | ((flags & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0), 0);
	int ar = mount_api_allowed();
	if (ar) return ar;
	vfs_mount_t *m = vfs_mount_clone_detached(kp, vfs_path_mnt_flags(kp));
	if (!m) return -ENOENT;
	vfs_mount_hold(m);   /* across the fd's making: none would free it meanwhile */
	r = vfs_mount_fd(m, cloexec);
	vfs_mount_put(m);
	return r;
}

static long sys_fspick(int dfd, const char *upath, unsigned int flags)
{
	if (flags & ~(FSPICK_CLOEXEC | FSPICK_SYMLINK_NOFOLLOW | FSPICK_NO_AUTOMOUNT | FSPICK_EMPTY_PATH)) return -EINVAL;
	int ar = mount_api_allowed();
	if (ar) return ar;
	long r;
	vfs_mount_t *m = mountapi_fd_mount(dfd, upath, flags & FSPICK_EMPTY_PATH, &r);
	if (r) return r;
	if (!m) {
		PATHBUF(kp);
		if (!kp) return -ENOMEM;
		r = mountapi_path(dfd, upath, flags & FSPICK_EMPTY_PATH, kp);
		if (r) return r;
		m = vfs_mount_rooted(kp);
		if (!m) return -EINVAL;   /* Linux: the path must be a mount's root */
	}
	fs_ctx_t *c = kmalloc(sizeof(*c));
	if (!c) { vfs_mount_put(m); return -ENOMEM; }
	memset(c, 0, sizeof(*c));
	static const mutex_t unlocked = MUTEX_INIT;
	c->lock = unlocked;
	size_t l = strlen(m->fstype_name);
	if (l >= sizeof c->fstype) l = sizeof c->fstype - 1;
	memcpy(c->fstype, m->fstype_name, l);
	memcpy(c->source, m->source, sizeof c->source - 1 < sizeof m->source ? sizeof c->source - 1 : sizeof m->source);
	c->m = m;
	c->picked = 1;
	vfs_mount_ctx_hold(m);
	int fd = fsctx_fd(c, flags & FSPICK_CLOEXEC);
	if (fd < 0) { vfs_mount_ctx_put(m); kfree(c); }
	return fd;
}

static long sys_mount_setattr(int dfd, const char *upath, unsigned int flags, const void *uattr, size_t usize)
{
	if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_RECURSIVE_ | AT_NO_AUTOMOUNT_)) return -EINVAL;
	if (usize < MOUNT_ATTR_SIZE_VER0) return -EINVAL;
	if (usize > 4096) return -E2BIG;
	uint64_t a[4];   /* attr_set, attr_clr, propagation, userns_fd */
	if (copy_from_user(a, uattr, sizeof a)) return -EFAULT;
	for (size_t i = sizeof a; i < usize; i++) {   /* a newer struct's fields: only zeros, as copy_struct_from_user */
		uint8_t z;
		if (copy_from_user(&z, (const uint8_t *)uattr + i, 1)) return -EFAULT;
		if (z) return -E2BIG;
	}
	uint64_t set = a[0], clr = a[1], prop = a[2];
	if ((set | clr) & ~(uint64_t)MOUNT_ATTR_ALL) return -EINVAL;
	if ((set | clr) & MOUNT_ATTR_IDMAP) return -EINVAL;
	if (prop && prop != MS_PRIVATE && prop != MS_SLAVE && prop != MS_SHARED && prop != MS_UNBINDABLE) return -EINVAL;
	/* the atime: changed only as a whole, clearing MOUNT_ATTR__ATIME (Linux build_mount_kattr) */
	if ((set & MOUNT_ATTR__ATIME) && (clr & MOUNT_ATTR__ATIME) != MOUNT_ATTR__ATIME) return -EINVAL;
	unsigned long sms, cms;
	long r = attr_to_ms(set, &sms);
	if (!r) r = attr_to_ms(clr & ~(uint64_t)MOUNT_ATTR__ATIME, &cms);
	if (r) return r;
	cms &= ~MS_RELATIME;   /* attr_to_ms's default, not a request */
	if (!(set & MOUNT_ATTR__ATIME) && !(clr & MOUNT_ATTR__ATIME)) sms &= ~MS_RELATIME;
	if ((clr & MOUNT_ATTR__ATIME) == MOUNT_ATTR__ATIME) cms |= MS_ATIME_MASK;
	int ar = mount_api_allowed();
	if (ar) return ar;
	vfs_mount_t *m = mountapi_fd_mount(dfd, upath, flags & AT_EMPTY_PATH, &r);
	if (r) return r;
	if (!m) {
		PATHBUF(kp);
		if (!kp) return -ENOMEM;
		r = mountapi_path(dfd, upath, flags & AT_EMPTY_PATH, kp);
		if (r) return r;
		m = vfs_mount_rooted(kp);
		if (!m) return -EINVAL;
	}
	r = (flags & AT_RECURSIVE_) ? vfs_mount_set_flags_below(m, sms, cms) : vfs_mount_set_flags(m, sms, cms);
	vfs_mount_put(m);
	return r;   /* the propagation: none to keep (no peer groups), as mount(2) */
}

/* the calls by number: one number on every arch */
/* ── statmount, listmount (Linux 6.8) ─────────────────────────────────────
 * Both name a mount by its unique 64-bit ID (statx STATX_MNT_ID_UNIQUE, and
 * what listmount answers) in a struct mnt_id_req; only mounts of the caller's
 * namespace are found (ENOENT), and one the caller's root does not reach needs
 * CAP_SYS_ADMIN (EPERM). statmount fills the parts of struct statmount the
 * request mask asks for that Ranix has, and says which in its mask:
 * the superblock's device, magic and flags, the mount's IDs, attributes and
 * propagation (always private here: Ranix keeps no peer groups), the strings
 * fs type, mount root, mount point and source, and the supported mask. Mount
 * options as text, the namespace ID, fs subtype, option arrays and ID maps are
 * not there, so never set in mask. The strings follow the 512-byte struct;
 * a buffer without room for them is EOVERFLOW, one shorter than the struct
 * gets its start. listmount answers the IDs of the mounts below a mount
 * (LSMT_ROOT: every mount the caller's root reaches, its own included) in
 * ascending order after param (LISTMOUNT_REVERSE: descending, before it). */
#define LSMT_ROOT              0xffffffffffffffffULL
#define LISTMOUNT_REVERSE      0x1
#define MNT_ID_REQ_SIZE_VER0   24
#define MNT_ID_REQ_SIZE_VER1   32
#define STATMOUNT_SB_BASIC        0x0001
#define STATMOUNT_MNT_BASIC       0x0002
#define STATMOUNT_PROPAGATE_FROM  0x0004
#define STATMOUNT_MNT_ROOT        0x0008
#define STATMOUNT_MNT_POINT       0x0010
#define STATMOUNT_FS_TYPE         0x0020
#define STATMOUNT_SB_SOURCE       0x0200
#define STATMOUNT_SUPPORTED_MASK  0x1000
#define STATMOUNT_HAVE (STATMOUNT_SB_BASIC | STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM | \
                        STATMOUNT_MNT_ROOT | STATMOUNT_MNT_POINT | STATMOUNT_FS_TYPE | \
                        STATMOUNT_SB_SOURCE | STATMOUNT_SUPPORTED_MASK)

struct mnt_id_req_k { uint32_t size, spare; uint64_t mnt_id, param, mnt_ns_id; };

struct statmount_k {
	uint32_t size, mnt_opts;
	uint64_t mask;
	uint32_t sb_dev_major, sb_dev_minor;
	uint64_t sb_magic;
	uint32_t sb_flags, fs_type;
	uint64_t mnt_id, mnt_parent_id;
	uint32_t mnt_id_old, mnt_parent_id_old;
	uint64_t mnt_attr, mnt_propagation, mnt_peer_group, mnt_master, propagate_from;
	uint32_t mnt_root, mnt_point;
	uint64_t mnt_ns_id;
	uint32_t fs_subtype, sb_source, opt_num, opt_array, opt_sec_num, opt_sec_array;
	uint64_t supported_mask;
	uint32_t mnt_uidmap_num, mnt_uidmap, mnt_gidmap_num, mnt_gidmap;
	uint64_t spare2[43];
};
_Static_assert(sizeof(struct statmount_k) == 512, "Linux's struct statmount");

/* the request, read as copy_struct_from_user; its mount's mountinfo ID in *id
 * (0 for LSMT_ROOT when root_ok) */
static long mnt_id_req_in(const void *ureq, struct mnt_id_req_k *r, int root_ok, uint32_t *id)
{
	uint32_t usize;
	if (copy_from_user(&usize, ureq, sizeof usize)) return -EFAULT;
	if (usize < MNT_ID_REQ_SIZE_VER0) return -EINVAL;
	if (usize > PAGE_SIZE) return -E2BIG;
	memset(r, 0, sizeof *r);
	size_t have = usize < sizeof *r ? usize : sizeof *r;
	if (copy_from_user(r, ureq, have)) return -EFAULT;
	for (size_t i = sizeof *r; i < usize; i++) {   /* a newer struct's fields: only zeros */
		uint8_t z;
		if (copy_from_user(&z, (const uint8_t *)ureq + i, 1)) return -EFAULT;
		if (z) return -E2BIG;
	}
	if (r->spare) return -EINVAL;
	if (r->mnt_ns_id) return -ENOENT;   /* Ranix gives namespaces no IDs: none is found */
	if (root_ok && r->mnt_id == LSMT_ROOT) { *id = 0; return 0; }
	if (r->mnt_id <= MNT_UNIQUE_ID_OFFSET || r->mnt_id > MNT_UNIQUE_ID_OFFSET + 0xffffffffULL)
		return r->mnt_id <= MNT_UNIQUE_ID_OFFSET ? -EINVAL : -ENOENT;
	*id = (uint32_t)(r->mnt_id - MNT_UNIQUE_ID_OFFSET);
	return 0;
}

/* a string field: at *off in str, NUL-ended; 0, or -EOVERFLOW past cap */
static int statmount_str(char *str, size_t *len, size_t cap, uint32_t *off, const char *v)
{
	size_t n = strlen(v) + 1;
	if (*len + n > cap) return -EOVERFLOW;
	memcpy(str + *len, v, n);
	*off = (uint32_t)*len;
	*len += n;
	return 0;
}

static void statmount_fill(struct statmount_k *sm, const vfs_mount_stat_t *ms, uint64_t want)
{
	unsigned long fl = ms->flags;
	if (want & STATMOUNT_SB_BASIC) {
		sm->sb_dev_major = sdev_major(ms->sdev);
		sm->sb_dev_minor = sdev_minor(ms->sdev);
		sm->sb_magic = (uint64_t)fstype_to_magic(ms->fstype);
		sm->sb_flags = (fl & MS_RDONLY) ? 1 /* SB_RDONLY */ : 0;
	}
	if (want & STATMOUNT_MNT_BASIC) {
		sm->mnt_id = MNT_UNIQUE_ID_OFFSET + ms->mnt_id;
		sm->mnt_parent_id = MNT_UNIQUE_ID_OFFSET + ms->parent_id;
		sm->mnt_id_old = ms->mnt_id;
		sm->mnt_parent_id_old = ms->parent_id;
		sm->mnt_attr = ((fl & MS_RDONLY) ? MOUNT_ATTR_RDONLY : 0) | ((fl & MS_NOSUID) ? MOUNT_ATTR_NOSUID : 0) |
		               ((fl & MS_NODEV) ? MOUNT_ATTR_NODEV : 0) | ((fl & MS_NOEXEC) ? MOUNT_ATTR_NOEXEC : 0) |
		               ((fl & MS_NOATIME) ? MOUNT_ATTR_NOATIME : (fl & MS_STRICTATIME) ? MOUNT_ATTR_STRICTATIME : 0) |
		               ((fl & MS_NODIRATIME) ? MOUNT_ATTR_NODIRATIME : 0) |
		               ((fl & MS_NOSYMFOLLOW) ? MOUNT_ATTR_NOSYMFOLLOW : 0);
		sm->mnt_propagation = MS_PRIVATE;
	}
	if (want & STATMOUNT_SUPPORTED_MASK) sm->supported_mask = STATMOUNT_HAVE;
	sm->mask = want & (STATMOUNT_SB_BASIC | STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM |
	                   STATMOUNT_SUPPORTED_MASK);
}

static long statmount_strings(struct statmount_k *sm, const vfs_mount_stat_t *ms, uint64_t want,
                              char *str, size_t cap, size_t *len)
{
	static const struct { uint64_t bit; } order[] = {
		{ STATMOUNT_FS_TYPE }, { STATMOUNT_MNT_ROOT }, { STATMOUNT_MNT_POINT }, { STATMOUNT_SB_SOURCE } };
	for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
		uint64_t b = order[i].bit;
		if (!(want & b) || (b == STATMOUNT_MNT_POINT && !ms->shown)) continue;
		const char *v = b == STATMOUNT_FS_TYPE ? ms->fstype : b == STATMOUNT_MNT_ROOT ? "/" :
		                b == STATMOUNT_MNT_POINT ? ms->point : ms->source;
		uint32_t *off = b == STATMOUNT_FS_TYPE ? &sm->fs_type : b == STATMOUNT_MNT_ROOT ? &sm->mnt_root :
		                b == STATMOUNT_MNT_POINT ? &sm->mnt_point : &sm->sb_source;
		if (statmount_str(str, len, cap, off, v)) return -EOVERFLOW;
		sm->mask |= b;
	}
	return 0;
}

static long sys_statmount(const void *ureq, void *ubuf, size_t bufsize, unsigned int flags)
{
	if (flags) return -EINVAL;
	struct mnt_id_req_k r;
	uint32_t id;
	long e = mnt_id_req_in(ureq, &r, 0, &id);
	if (e) return e;
	if (!access_ok(ubuf, bufsize)) return -EFAULT;
	struct { vfs_mount_stat_t ms; struct statmount_k sm; char str[512]; } *k = kmalloc(sizeof *k);
	if (!k) return -ENOMEM;
	memset(&k->sm, 0, sizeof k->sm);
	e = vfs_mount_stat(id, &k->ms);
	if (!e && !k->ms.shown && !capable_task(task_current(), CAP_SYS_ADMIN)) e = -EPERM;
	size_t len = 0;
	size_t cap = bufsize > sizeof k->sm ? bufsize - sizeof k->sm : 0;
	if (cap > sizeof k->str) cap = sizeof k->str;
	if (!e) {
		statmount_fill(&k->sm, &k->ms, r.param);
		e = statmount_strings(&k->sm, &k->ms, r.param, k->str, cap, &len);
	}
	size_t head = bufsize < sizeof k->sm ? bufsize : sizeof k->sm;
	k->sm.size = (uint32_t)(head + len);
	if (!e && len && copy_to_user((char *)ubuf + sizeof k->sm, k->str, len)) e = -EFAULT;
	if (!e && copy_to_user(ubuf, &k->sm, head)) e = -EFAULT;
	kfree(k);
	return e;
}

static long sys_listmount(const void *ureq, uint64_t *uids, size_t nr, unsigned int flags)
{
	if (flags & ~(unsigned)LISTMOUNT_REVERSE) return -EINVAL;
	struct mnt_id_req_k r;
	uint32_t top;
	long e = mnt_id_req_in(ureq, &r, 1, &top);
	if (e) return e;
	if (nr > (size_t)0x7fffffff / sizeof(uint64_t)) return -EOVERFLOW;
	if (!access_ok(uids, nr * sizeof(uint64_t))) return -EFAULT;
	if (top) {
		vfs_mount_stat_t *ms = kmalloc(sizeof *ms);
		if (!ms) return -ENOMEM;
		e = vfs_mount_stat(top, ms);
		if (!e && !ms->shown && !capable_task(task_current(), CAP_SYS_ADMIN)) e = -EPERM;
		kfree(ms);
		if (e) return e;
	}
	/* every ID first, the table read once; again if it grew in between */
	uint32_t *ids = NULL;
	long n = 0;
	for (size_t cap = 64; ; cap = (size_t)n + 64) {
		kfree(ids);
		ids = kmalloc(cap * sizeof *ids);
		if (!ids) return -ENOMEM;
		n = vfs_mount_list(top, ids, cap);
		if (n < 0) { kfree(ids); return n; }
		if ((size_t)n <= cap) break;
	}
	/* in order, then the ones after param (before it, reversed) */
	for (long i = 1; i < n; i++)
		for (long j = i; j > 0 && ids[j - 1] > ids[j]; j--) { uint32_t t = ids[j]; ids[j] = ids[j - 1]; ids[j - 1] = t; }
	int rev = flags & LISTMOUNT_REVERSE;
	long out = 0;
	for (long i = 0; i < n && (size_t)out < nr && !e; i++) {
		uint64_t u = MNT_UNIQUE_ID_OFFSET + ids[rev ? n - 1 - i : i];
		if (r.param && (rev ? u >= r.param : u <= r.param)) continue;
		if (copy_to_user(uids + out, &u, sizeof u)) e = -EFAULT;
		else out++;
	}
	kfree(ids);
	return e ? e : out;
}

static int syscall_mountapi(long n, const long *a, long *ret)
{
	switch (n) {
	case 428: *ret = sys_open_tree((int)a[0], (const char *)a[1], (unsigned int)a[2]); return 1;
	case 429: *ret = sys_move_mount((int)a[0], (const char *)a[1], (int)a[2], (const char *)a[3], (unsigned int)a[4]); return 1;
	case 430: *ret = sys_fsopen((const char *)a[0], (unsigned int)a[1]); return 1;
	case 431: *ret = sys_fsconfig((int)a[0], (unsigned int)a[1], (const char *)a[2], (const void *)a[3], (int)a[4]); return 1;
	case 432: *ret = sys_fsmount((int)a[0], (unsigned int)a[1], (unsigned int)a[2]); return 1;
	case 433: *ret = sys_fspick((int)a[0], (const char *)a[1], (unsigned int)a[2]); return 1;
	case 442: *ret = sys_mount_setattr((int)a[0], (const char *)a[1], (unsigned int)a[2], (const void *)a[3], (size_t)a[4]); return 1;
	case SYS_ARCH_STATMOUNT: *ret = sys_statmount((const void *)a[0], (void *)a[1], (size_t)a[2], (unsigned int)a[3]); return 1;
	case SYS_ARCH_LISTMOUNT: *ret = sys_listmount((const void *)a[0], (uint64_t *)a[1], (size_t)a[2], (unsigned int)a[3]); return 1;
	}
	return 0;
}
