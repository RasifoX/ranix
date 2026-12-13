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
	if (c->m) vfs_mount_put(c->m);
	kfree(c);
	return 0;
}

/* Linux hands back the context's messages here; Ranix keeps none */
static ssize_t fsctx_read(vfs_file_t *f, void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return -ENODATA;
}

static vfs_fops_t fsctx_fops = { .close = fsctx_close, .read = fsctx_read, .anon_name = "[fscontext]" };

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
	vfs_mount_t *m = vfs_mount_new_detached(c->fstype, data, mnt_flags_of(fl), c->source);
	if (!m) return -EINVAL;
	vfs_mount_hold(m);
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
	int fd = fsctx_fd(c, flags & FSPICK_CLOEXEC);
	if (fd < 0) { vfs_mount_put(m); kfree(c); }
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
	}
	return 0;
}
