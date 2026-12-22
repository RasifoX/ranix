/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── path helper ─────────────────────────────────────────── */


/* Copy a user path into a PATH_MAX kernel buffer. -EFAULT on a bad pointer,
 * -ENAMETOOLONG if it does not fit (no NUL within PATH_MAX). */
static int copy_path_from_user(char *dst, const char *upath)
{
	long r = strncpy_from_user(dst, upath, PATH_MAX);
	if (r < 0) return -EFAULT;
	if (r >= PATH_MAX) return -ENAMETOOLONG;
	return 0;
}

/* Is the caller's path ""? A NULL one counts. 1, 0, or -EFAULT. (Not
 * strncpy_from_user with room for one: that ends any string at "", and a mount
 * was then looked for by the directory fd alone.) */
static int upath_empty(const char *upath)
{
	char c;
	if (!upath) return 1;
	return copy_from_user(&c, upath, 1) ? -EFAULT : c == '\0';
}

/* The cwd as an absolute kernel path in out (PATH_MAX): what AT_FDCWD names
 * with AT_EMPTY_PATH */
static int resolve_cwd(char *out)
{
	process_t *p = task_current();
	fs_path_t *cwd = fs_cwd_get(p->fs);
	memcpy(out, cwd->s, strlen(cwd->s) + 1);
	fs_path_put(cwd);
	return vfs_walk_from(p, NULL);
}

/* Strip trailing '/' from a kernel path, keeping a lone "/". Linux's path walk
 * ignores trailing slashes ("a/b/" names "b"); without this a tool that appends
 * one (busybox mkdir -p, apk's dir extraction) makes the parent split see an
 * empty final component. Operates in place on a mutable kernel buffer. */

static int path_trim_trailing_slash(char *p)
{
	int n = (int)strlen(p), cut = 0;
	while (n > 1 && p[n - 1] == '/') { p[--n] = '\0'; cut = 1; }
	return cut;
}

/* The path of the directory dirfd names, into base (PATH_MAX), for a walk:
 * from where it stands now (vfs_file_dirpath), or by its opening path where the
 * cache keeps no position. *top: as vfs_file_dirpath. */
static int dirfd_base(process_t *p, int dirfd, char *base, vfs_dentry_t **top)
{
	vfs_file_t *f = (p && p->fds) ? fget_raw(p->fds, dirfd) : NULL;
	int r = 0;
	*top = NULL;
	if (!f) return -EBADF;
	if (!f->inode)                     r = -9;
	else if (!S_ISDIR(f->inode->mode)) r = -20;                /* ENOTDIR */
	else if ((r = vfs_file_dirpath(f, base, top)) == 1) {
		r = f->path[0] == '/' ? 0 : -9;
		if (!r) memcpy(base, f->path, strlen(f->path) + 1);
	}
	fput(f);
	return r;
}

/* resolve a (possibly dirfd-relative) user path to an absolute kernel path.
 * `out` must hold PATH_MAX bytes. A relative path is joined onto its base in a
 * heap scratch buffer so this stays a single PATH_MAX stack frame. */
/* *end (if given): how the caller's path ends. The path is trimmed (mkdir, rename
 * and the rest want the name), but its end says more: "x/" can only be a directory
 * (Linux LOOKUP_DIRECTORY), and "." , ".." and "/" name no entry, so nothing there
 * can be made, removed or renamed. Read off the copy made here: copying the user's
 * path a second time to look at its last byte cost open and stat 250 ns each (c1023). */
enum { PATH_END_SLASH = 1, PATH_END_DOT = 2, PATH_END_DOTDOT = 4, PATH_END_ROOT = 8 };
#define PATH_END_NO_NAME (PATH_END_DOT | PATH_END_DOTDOT | PATH_END_ROOT)

static int path_end_trim(char *p)
{
	int end = path_trim_trailing_slash(p) ? PATH_END_SLASH : 0;
	int n = (int)strlen(p);
	if (n > 2 && p[n - 1] == '.' && p[n - 2] == '.' && p[n - 3] == '/') return end | PATH_END_DOTDOT;
	if (n > 1 && p[n - 1] == '.' && p[n - 2] == '/') return end | PATH_END_DOT;
	if (n == 1 && p[0] == '/') return PATH_END_ROOT;
	if (p[0] == '.') return end | (n == 1 ? PATH_END_DOT : n == 2 && p[1] == '.' ? PATH_END_DOTDOT : 0);
	return end;
}

static int resolve_path_end(char *out, int dirfd, const char *upath, int *end)
{
	*end = 0;
	int r = copy_path_from_user(out, upath);
	if (r) return r;
	/* "" names nothing; joined onto the base it would silently mean the cwd */
	if (!out[0]) return -ENOENT;
	process_t *p = task_current();
	*end = path_end_trim(out);
	if (out[0] == '/') return vfs_walk_from(p, NULL);
	char *tmp = pathbuf_get();          /* the cache, as kp itself */
	if (!tmp) return -ENOMEM;
	vfs_dentry_t *top = NULL;
	if (dirfd == AT_FDCWD) {
		fs_path_t *cwd = fs_cwd_get(p->fs);   /* held: a CLONE_FS sibling may chdir meanwhile */
		memcpy(tmp, cwd->s, strlen(cwd->s) + 1);
		fs_path_put(cwd);
	} else if (!(r = dirfd_base(p, dirfd, tmp, &top))) {
		vfs_walk_anchor(p, tmp);
	}
	if (!r) r = vfs_walk_from(p, top);
	int blen = r ? 0 : (int)strlen(tmp), plen = (int)strlen(out);
	if (!r && blen + 1 + plen >= PATH_MAX) r = -ENAMETOOLONG;
	if (r) { pathbuf_release(tmp); return r; }
	if (blen == 0 || tmp[blen - 1] != '/') tmp[blen++] = '/';
	memcpy(tmp + blen, out, plen);
	tmp[blen + plen] = '\0';
	memcpy(out, tmp, blen + plen + 1);
	pathbuf_release(tmp);
	return 0;
}

/* The path as open, stat and the like take it: they look at the file once and
 * check for themselves what a slash asks (*slash). */
static int resolve_path_slash(char *out, int dirfd, const char *upath, int *slash)
{
	int end, r = resolve_path_end(out, dirfd, upath, &end);
	*slash = end & PATH_END_SLASH;
	return r;
}

/* "x/" of a file that is there: a directory, or a link to one, which is then the
 * directory itself even to a call that takes a link as it is (lchown, readlink). */
static int path_as_directory(char *path)
{
	vfs_stat_t vs = {0};
	if (vfs_lstat(path, &vs) != 0) return -ENOENT;
	if (!S_ISLNK(vs.mode)) return S_ISDIR(vs.mode) ? 0 : -ENOTDIR;
	if (vfs_stat(path, &vs) != 0) return -ENOENT;
	if (!S_ISDIR(vs.mode)) return -ENOTDIR;
	PATHBUF(real);
	if (!real) return -ENOMEM;
	if (vfs_real_path(path, real) == 0) memcpy(path, real, strlen(real) + 1);
	return 0;
}

/* A path to a file that is there, which is what most calls take: "file/" is
 * ENOTDIR before anything else. Each call checked it on its own or not at all:
 * access("sh/") said yes, and systemd v247's $PATH search, which counts on ENOTDIR
 * there, found no command; acct("file/") took the file. */
static int resolve_path(char *out, int dirfd, const char *upath)
{
	int end, r = resolve_path_end(out, dirfd, upath, &end);
	return r || !(end & PATH_END_SLASH) ? r : path_as_directory(out);
}

/* stat of the directory the last name of path is in; ENOTDIR when it is none */
static int parent_stat(char *path, vfs_stat_t *vs)
{
	char *name = strrchr(path, '/');
	char *cut = name == path ? path + 1 : name, c = *cut;
	*cut = '\0';
	int r = vfs_stat(path, vs) != 0 ? -ENOENT : S_ISDIR(vs->mode) ? 0 : -ENOTDIR;
	*cut = c;
	return r;
}

/* A name to make (mkdir, mknod, symlink, link). "new/" is no name for anything but
 * a directory, and what ends in "." or ".." is there already. */
static int resolve_new_path(char *out, int dirfd, const char *upath, int directory)
{
	int end, r = resolve_path_end(out, dirfd, upath, &end);
	if (r || !end || (end == PATH_END_SLASH && directory)) return r;
	vfs_stat_t vs = {0};
	return vfs_lstat(out, &vs) == 0 ? -EEXIST : -ENOENT;
}

/* ── fs syscalls ─────────────────────────────────────────── */

static long sys_mkdirat(int dirfd, const char *path, mode_t mode)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_new_path(kp, dirfd, path, 1);
	return r ? r : vfs_mkdir(kp, mode);
}

/* A directory holds only "." and ".." when empty. The cursor belongs to the
 * filesystem (a byte offset on ext2), so step by next_off as getdents does. */
/* 1 empty, 0 not, -ENOTDIR when the name is no longer a directory */
static int dir_is_empty(const char *kp)
{
	vfs_dirent_t de;
	int r;
	uint32_t idx = 0;
	while ((r = vfs_readdir(kp, idx, &de)) == 0) {
		if (strcmp(de.name, ".") != 0 && strcmp(de.name, "..") != 0) return 0;
		idx = de.next_off;
	}
	return r == -ENOTDIR ? -ENOTDIR : 1;
}

/* what vfs_remove says, a failure without a reason as ENOENT */
static long remove_name(const char *kp, int directory)
{
	int r = vfs_remove(kp, directory);
	return r == -EROFS || r == -EBUSY || r == -EACCES || r == -EPERM || r == -ENOTDIR || r == -EISDIR || r == -ENOTEMPTY
	       ? r : (r == 0 ? 0 : -ENOENT);
}

static long unlink_path(int dirfd, const char *path)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int end, r = resolve_path_end(kp, dirfd, path, &end);
	if (r) return r;
	vfs_stat_t vs = {0};
	if (vfs_lstat(kp, &vs) != 0) return -ENOENT;
	if (S_ISDIR(vs.mode)) return -EISDIR;
	if (end & PATH_END_SLASH) return -ENOTDIR;   /* a link too: the name goes, not what it leads to */
	return remove_name(kp, 0);
}

static long rmdir_path(int dirfd, const char *path)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int end, r = resolve_path_end(kp, dirfd, path, &end);
	if (r) return r;
	vfs_stat_t vs = {0};
	if (vfs_lstat(kp, &vs) != 0) return -ENOENT;
	/* On ext2 rmdir(".") removed the directory the caller stood in; on tmpfs it
	 * was ENOENT. */
	if (end & PATH_END_NO_NAME) return end & PATH_END_DOT ? -EINVAL : end & PATH_END_DOTDOT ? -ENOTEMPTY : -EBUSY;
	if (!S_ISDIR(vs.mode)) return -ENOTDIR;
	/* the name goes from its parent's mount: a filesystem mounted on the
	 * directory is the directory's EBUSY, not EROFS (LTP rmdir02) */
	if (vfs_parent_mnt_flags(kp) & MS_RDONLY) return -EROFS;
	vfs_stat_t ps = {0};   /* a mount point is EBUSY before its mounted tree's emptiness counts */
	if (parent_stat(kp, &ps) == 0 && ps.sdev != vs.sdev) return -EBUSY;
	if (!vs.rmdir_own) { int e = dir_is_empty(kp); if (e < 0) return e; if (!e) return -ENOTEMPTY; }
	return remove_name(kp, 1);
}

static long sys_unlinkat(int dirfd, const char *path, int flags)
{
	if (flags & ~AT_REMOVEDIR) return -EINVAL;
	return flags & AT_REMOVEDIR ? rmdir_path(dirfd, path) : unlink_path(dirfd, path);
}

#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE  2
#define RENAME_WHITEOUT  4

/* What the ends of rename's two paths forbid (Linux do_renameat2): "." and ".."
 * are never moved or replaced, and "x/" is no name for anything but a directory.
 * Only looked at when a path ends in one of these. */
static int rename_ends(char *ko, int oend, char *kn, int nend, unsigned flags)
{
	vfs_stat_t os = {0}, ns = {0}, dir = {0};
	int old = vfs_lstat(ko, &os) == 0, new = vfs_lstat(kn, &ns) == 0;
	int r = old ? 0 : parent_stat(ko, &dir);
	if (!r && !new) r = parent_stat(kn, &dir);
	if (r) return r;
	if (oend & PATH_END_NO_NAME) return -EBUSY;
	if (nend & PATH_END_NO_NAME) return flags & RENAME_NOREPLACE ? -EEXIST : -EBUSY;
	if (!old || (!new && (flags & RENAME_EXCHANGE))) return -ENOENT;
	if (new && (flags & RENAME_NOREPLACE)) return -EEXIST;
	/* the new name takes what the old one is, or, in an exchange, keeps its own */
	int to_dir = flags & RENAME_EXCHANGE ? S_ISDIR(ns.mode) : S_ISDIR(os.mode);
	if ((oend & PATH_END_SLASH) && !S_ISDIR(os.mode)) return -ENOTDIR;
	if ((nend & PATH_END_SLASH) && !to_dir) return -ENOTDIR;
	return 0;
}

/* rename takes two paths; stage them on the heap so the kernel-stack frame
 * stays a single pointer pair, not 2×PATH_MAX. flags: RENAME_*, checked.
 * NOREPLACE and EXCHANGE are one step in the filesystem (vfs_rename_flags): the
 * exchange was three renames through a temporary name, so a crash or another task
 * could see one name gone, and every error read ENOENT */
static long rename_paths(int olddirfd, const char *old, int newdirfd, const char *new, unsigned flags)
{
	char *ko = kmalloc(PATH_MAX);
	if (!ko) return -ENOMEM;
	char *kn = kmalloc(PATH_MAX);
	if (!kn) { kfree(ko); return -ENOMEM; }
	int oend, nend = 0;
	long ret = resolve_path_end(ko, olddirfd, old, &oend);
	if (!ret) ret = resolve_path_end(kn, newdirfd, new, &nend);
	if (!ret && (oend | nend)) ret = rename_ends(ko, oend, kn, nend, flags);
	if (!ret) ret = vfs_rename_flags(ko, kn, flags & RENAME_EXCHANGE ? VFS_RENAME_EXCHANGE
	                                       : flags & RENAME_NOREPLACE ? VFS_RENAME_NOREPLACE : 0);
	kfree(ko); kfree(kn);
	return ret;
}

static long sys_renameat(int olddirfd, const char *old, int newdirfd, const char *newp)
{
	return rename_paths(olddirfd, old, newdirfd, newp, 0);
}

static long sys_renameat2(int olddirfd, const char *old, int newdirfd, const char *newp, unsigned int flags)
{
	if (flags & ~(unsigned)(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) return -EINVAL;
	/* as Linux do_renameat2: a target that must not be there cannot be exchanged,
	 * and a whiteout with an exchange is an invalid request (EINVAL) before it is
	 * an unsupported one (LTP renameat201 case 6) */
	if ((flags & RENAME_EXCHANGE) && (flags & (RENAME_NOREPLACE | RENAME_WHITEOUT))) return -EINVAL;
	if (flags & RENAME_WHITEOUT) return -EOPNOTSUPP;   /* no overlay whiteouts */
	return rename_paths(olddirfd, old, newdirfd, newp, flags);
}

/* the calls from before the *at ones, on the machines that have them */
static long sys_mkdir(const char *path, mode_t mode) { return sys_mkdirat(AT_FDCWD, path, mode); }
static long sys_unlink(const char *path) { return unlink_path(AT_FDCWD, path); }
static long sys_rmdir(const char *path) { return rmdir_path(AT_FDCWD, path); }
static long sys_rename(const char *old, const char *newp) { return rename_paths(AT_FDCWD, old, AT_FDCWD, newp, 0); }

/* ── stat syscalls ───────────────────────────────────────── */

static void fill_linux_stat(linux_stat_t *st, const vfs_stat_t *vs)
{
	memset(st, 0, sizeof(*st));
	st->st_dev     = vs->sdev ? sdev_encode(vs->sdev) : 1;
	st->st_mode    = vs->mode;
	st->st_ino     = vs->ino;
#ifdef ABI_STAT_INO32
	st->st_ino32   = (uint32_t)vs->ino;
#endif
	st->st_size    = (int64_t)vs->size;
	st->st_nlink   = vfs_stat_nlink(vs);
	st->st_uid     = from_kuid(current_user_ns(), vs->uid);   /* as the caller's namespace names it */
	st->st_gid     = from_kgid(current_user_ns(), vs->gid);
	st->st_blksize = vfs_stat_blksize(vs);
	st->st_blocks  = vfs_stat_blocks(vs);
	st->st_rdev    = vs->rdev;
	st->st_atime_sec = vs->atime; st->st_atime_nsec = vs->atime_nsec;
	st->st_mtime_sec = vs->mtime; st->st_mtime_nsec = vs->mtime_nsec;
	st->st_ctime_sec = vs->ctime; st->st_ctime_nsec = vs->ctime_nsec;
}

static long fd_getattr(int fd, vfs_stat_t *vs);   /* syscall_io.c */

/* The descriptor N when kp is /proc/<self>/fd/N, else -1: a file with no path
 * (pipe, socket, eventfd, memfd) is what such a link names, as Linux's magic
 * links do. Chromium's sandbox fstatat()s every entry of /proc/self/fd and
 * CHECKs that it works. */
static int proc_fd_number(const char *kp)
{
	const char *p = kp;
	process_t *cur = task_current();
	if (strncmp(p, "/proc/", 6) != 0) return -1;
	p += 6;
	if (strncmp(p, "self/fd/", 8) == 0) {
		p += 8;
	} else {
		long pid = 0;
		while (*p >= '0' && *p <= '9') pid = pid * 10 + (*p++ - '0');
		if (pid != task_vpid(cur) && pid != (long)cur->tgid) return -1;
		if (strncmp(p, "/fd/", 4) != 0) return -1;
		p += 4;
	}
	int n = 0;
	if (*p < '0' || *p > '9') return -1;
	while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
	return *p ? -1 : n;
}

/* What every form of stat says of a path: of a last symlink itself with
 * nofollow, though "link/" follows it, as Linux. */
static long path_getattr(int dirfd, const char *path, int nofollow, vfs_stat_t *vs)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int slash;
	int r = resolve_path_slash(kp, dirfd, path, &slash);
	if (r) return r;
	memset(vs, 0, sizeof *vs);
	if (nofollow && !slash) return vfs_lstat(kp, vs) ? -ENOENT : 0;
	if (vfs_stat(kp, vs) != 0) {
		int fd = proc_fd_number(kp);
		if (fd < 0 || fd_getattr(fd, vs) != 0) return -ENOENT;
	}
	return slash && !S_ISDIR(vs->mode) ? -ENOTDIR : 0;
}

static long stat_out(linux_stat_t *st, const vfs_stat_t *vs)
{
	linux_stat_t ks;
	fill_linux_stat(&ks, vs);
	return copy_to_user(st, &ks, sizeof(ks)) ? -EFAULT : 0;
}

static long sys_stat_path(const char *path, linux_stat_t *st)
{
	vfs_stat_t vs;
	long r = path_getattr(AT_FDCWD, path, 0, &vs);
	return r ? r : stat_out(st, &vs);
}

static long sys_lstat_path(const char *path, linux_stat_t *st)
{
	vfs_stat_t vs;
	long r = path_getattr(AT_FDCWD, path, 1, &vs);
	return r ? r : stat_out(st, &vs);
}

static long sys_newfstatat(int dirfd, const char *path, linux_stat_t *st, int flags)
{
	/* as vfs_statx: an unknown flag is EINVAL (LTP fstatat01: 9999 was taken) */
	if (flags & ~(AT_SYMLINK_NOFOLLOW | 0x800 /* NO_AUTOMOUNT */ | AT_EMPTY_PATH | 0x6000 /* sync type */)) return -EINVAL;
	vfs_stat_t vs;
	char c[2];
	int empty = (flags & AT_EMPTY_PATH) && strncpy_from_user(c, path, 2) >= 0 && !c[0];
	long r = empty ? fd_getattr(dirfd, &vs) : path_getattr(dirfd, path, flags & AT_SYMLINK_NOFOLLOW, &vs);
	return r ? r : stat_out(st, &vs);
}

/* R_OK=4 W_OK=2 X_OK=1 equal the FS_MAY_* bits. access() asks for the REAL
 * uid/gid, with capabilities only when the real uid is 0; AT_EACCESS asks for
 * the task as it is (fsuid/fsgid, effective capabilities), as Linux. acl_of: the
 * inode, if it has an ACL. */
static long access_mode(const vfs_stat_t *vs, vfs_inode_t *acl_of, int mode, int flags)
{
	if (mode & ~7) return -EINVAL;
	if (mode == 0) return 0;                        /* F_OK: exists */
	fs_cred_t c;
	if (flags & AT_EACCESS) fs_cred_task(task_current(), &c);
	else fs_cred_access(task_current(), &c);
	if (acl_of) return vfs_inode_permission(&c, acl_of, mode);
	return fs_permission(&c, vs->mode, vs->uid, vs->gid, mode);
}

/* flags: AT_EACCESS, AT_SYMLINK_NOFOLLOW (ask about the link itself) */
static long access_check(const char *kp, int mode, int flags)
{
	if (mode & ~7) return -EINVAL;
	vfs_stat_t vs = {0};
	int sr = (flags & AT_SYMLINK_NOFOLLOW) ? vfs_lstat(kp, &vs) : vfs_stat(kp, &vs);
	if (sr != 0) return -ENOENT;
	/* before any permission bit and for root too (Linux inode_permission) */
	if ((mode & 2) && vfs_ro_applies(vs.mode)) {
		unsigned long fl = (flags & AT_SYMLINK_NOFOLLOW) ? vfs_parent_mnt_flags(kp) : vfs_path_mnt_flags(kp);
		if (fl & MS_RDONLY) return -EROFS;
	}
	/* a link has no ACL, so the one that has is what kp leads to */
	vfs_dentry_t *d = vs.has_acl ? vfs_dentry_resolve(kp) : NULL;
	return access_mode(&vs, d ? d->inode : NULL, mode, flags);
}

/* faccessat2(fd, "", mode, AT_EMPTY_PATH): the open file itself (the cwd for AT_FDCWD) */
static long access_fd(int fd, int mode, int flags)
{
	process_t *p = task_current();
	vfs_stat_t vs = {0};
	if (fd == AT_FDCWD) {
		fs_path_t *cwd = fs_cwd_get(p->fs);
		int r = vfs_stat(cwd->s, &vs);
		vfs_dentry_t *d = !r && vs.has_acl ? vfs_dentry_resolve(cwd->s) : NULL;
		fs_path_put(cwd);
		return r ? -ENOENT : access_mode(&vs, d ? d->inode : NULL, mode, flags);
	}
	vfs_file_t *f = fget_raw(p->fds, fd);
	if (!f) return -EBADF;
	long r = access_mode(NULL, f->inode, mode, flags);
	fput(f);
	return r;
}

static long sys_access(const char *path, int mode)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, AT_FDCWD, path);
	if (r) return r;
	return access_check(kp, mode, 0);
}

/* faccessat(2) has three arguments; the flags are faccessat2's (Linux 5.8) */
static long sys_faccessat(int dirfd, const char *path, int mode, int flags)
{
	if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	if (flags & AT_EMPTY_PATH) {
		if (strncpy_from_user(kp, path, 2) >= 0 && kp[0] == '\0') return access_fd(dirfd, mode, flags);
	}
	int r = resolve_path(kp, dirfd, path);
	if (r) return r;
	return access_check(kp, mode, flags);
}

static long sys_truncate(const char *path, off_t len)
{
	if (len < 0) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, AT_FDCWD, path);
	if (r) return r;
	unsigned long mfl = vfs_path_mnt_flags(kp);
	vfs_dentry_t *de = vfs_dentry_resolve(kp);
	if (!de || !de->inode) return -ENOENT;
	vfs_inode_t *in = de->inode;
	if (S_ISDIR(in->mode)) return -EISDIR;
	if (!S_ISREG(in->mode)) return -EINVAL;
	if ((mfl & MS_RDONLY) || vfs_dentry_readonly(de)) return -EROFS;
	r = vfs_may_write(in);
	if (!r) r = vfs_ll_check_dentry(de, LANDLOCK_ACCESS_FS_TRUNCATE);
	if (r) return r;
	if (IS_APPEND(in)) return -EPERM;   /* Linux do_sys_truncate (immutable: vfs_may_write) */
	if (vfs_inode_write_busy(in)) return -ETXTBSY;   /* swap's blocks, a running image */
	if (!in->iops || !in->iops->truncate) return -EINVAL;
	r = vfs_lease_break_truncate(in);   /* as an open for writing would */
	if (r) return r;
	if (len > 0) { size_t one = 1; if (vfs_fsize_check(in, len - 1, &one)) return -EFBIG; }   /* RLIMIT_FSIZE */
	vfs_remove_privs(in);   /* a truncate is a write */
	uint64_t was = in->size;
	r = in->iops->truncate(in, len);
	if (!r && S_ISREG(in->mode) && (uint64_t)len < was) vm_unmap_file_beyond(in, (uint64_t)len);
	if (!r && S_ISREG(in->mode) && (uint64_t)len > was) filecopy_isize_extended(in, was);
	return r;
}

static long sys_ftruncate(int fd, off_t len)
{
	if (len < 0) return -EINVAL;
	process_t  *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);   /* pinned: a truncate can block on the disk */
	if (!f) return -EBADF;
	vfs_inode_t *in = f->inode;
	if (f->ll_notrunc) { fput(f); return -EACCES; }   /* Landlock: opened without TRUNCATE */
	int busy = vfs_inode_write_busy(in);
	long r = busy ? -ETXTBSY : -22;
	if (!busy && (f->flags & 3) != O_RDONLY && S_ISREG(in->mode) && (IS_IMMUTABLE(in) || IS_APPEND(in))) {
		fput(f);
		return -EPERM;   /* Linux do_ftruncate */
	}
	if (!busy && len > 0 && (f->flags & 3) != O_RDONLY && S_ISREG(in->mode)) {   /* RLIMIT_FSIZE */
		size_t one = 1;
		if (vfs_fsize_check(in, len - 1, &one)) { fput(f); return -EFBIG; }
	}
	if (!busy && (f->flags & 3) != O_RDONLY && S_ISREG(in->mode) && vfs_seal_resize(in, (uint64_t)len)) {
		fput(f);
		return -EPERM;   /* a memfd sealed against it */
	}
	if (!busy && (f->flags & 3) != O_RDONLY && !S_ISDIR(in->mode) && in->iops && in->iops->truncate) {
		vfs_remove_privs(in);   /* a truncate is a write */
		uint64_t was = in->size;
		r = in->iops->truncate(in, len);
		/* what is mapped past the new end goes, as Linux (unmap_mapping_range) */
		if (!r && S_ISREG(in->mode) && (uint64_t)len < was) vm_unmap_file_beyond(in, (uint64_t)len);
		if (!r && S_ISREG(in->mode) && (uint64_t)len > was) filecopy_isize_extended(in, was);
	}
	fput(f);
	return r;
}

/* ── getdents64 ──────────────────────────────────────────── */

#define DT_FIFO  1
#define DT_CHR   2
#define DT_DIR   4
#define DT_BLK   6
#define DT_REG   8
#define DT_LNK  10
#define DT_SOCK 12

static uint8_t dirent_type(mode_t m)
{
	return S_ISREG(m)  ? DT_REG  : S_ISDIR(m)  ? DT_DIR  : S_ISLNK(m) ? DT_LNK :
	       S_ISCHR(m)  ? DT_CHR  : S_ISBLK(m)  ? DT_BLK  :
	       S_ISFIFO(m) ? DT_FIFO : S_ISSOCK(m) ? DT_SOCK : 0;
}

/* One directory record in buf, reclen bytes, zeroed. getdents64's linux_dirent64
 * is ino, off, reclen, type, name. The old getdents (x86_64, 32-bit ARM, i386)
 * keeps the linux_dirent of before d_type: ino, off, reclen, name, and the type
 * in the record's last byte, after the name's NUL and padding. Its ino and off
 * are longs: an inode number that does not fit one is EOVERFLOW. */
#define OLD_DIRENT_NAME (2 * sizeof(long) + 2)

static size_t dirent_reclen(int namelen, int old)
{
	size_t to = old ? sizeof(long) : 8;
	return ((old ? OLD_DIRENT_NAME + namelen + 2 : (size_t)19 + namelen + 1) + to - 1) & ~(to - 1);
}

static int dirent_fill(uint8_t *e, size_t reclen, const vfs_dirent_t *vde, int namelen, int old)
{
	memset(e, 0, reclen);
	if (old) {
		if ((unsigned long)vde->ino != vde->ino) return -EOVERFLOW;
		*(unsigned long *)e = (unsigned long)vde->ino;
		*(long *)(e + sizeof(long)) = (long)vde->next_off;
		*(uint16_t *)(e + 2 * sizeof(long)) = (uint16_t)reclen;
		e[reclen - 1] = dirent_type(vde->mode);
		memcpy(e + OLD_DIRENT_NAME, vde->name, namelen);
		return 0;
	}
	*(uint64_t *)(e + 0)  = vde->ino;
	*(int64_t  *)(e + 8)  = (int64_t)vde->next_off;
	*(uint16_t *)(e + 16) = (uint16_t)reclen;
	e[18] = dirent_type(vde->mode);
	memcpy(e + 19, vde->name, namelen);
	return 0;
}

static long getdents_common(int fd, void *buf, size_t bufsize, int old)
{
	if (!access_ok(buf, bufsize)) return -EFAULT;
	process_t  *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);   /* pinned: readdir can block on the disk */
	if (!f) return -EBADF;
	vfs_inode_t *inode = f->inode;
	if (!S_ISDIR(inode->mode)) { fput(f); return -ENOTDIR; }
	if (!inode->iops || !inode->iops->readdir) { fput(f); return -EOPNOTSUPP; }
	if (!bufsize) { fput(f); return -EINVAL; }
	/* a removed directory lists nothing, ENOENT (Linux IS_DEADDIR): tmpfs gave
	 * its "." and "..", ext2 an empty end (LTP getdents02) */
	if (vfs_dir_dead(inode)) { fput(f); return -ENOENT; }

	uint8_t *kbuf = kmalloc(bufsize > 4096 ? 4096 : bufsize);
	if (!kbuf) { fput(f); return -ENOMEM; }
	size_t bufcap = bufsize > 4096 ? 4096 : bufsize;

	size_t  offset = 0;
	long    total  = 0;
	uint32_t idx   = (uint32_t)f->pos;

	while (1) {
		vfs_dirent_t vde;
		int rrc = inode->iops->readdir(inode, idx, &vde);
		if (rrc != 0) {
			/* -1 is the end; anything else is a directory that could not be read
			 * whole, and a caller copying a tree must hear of it */
			if (rrc != -1 && !total) total = rrc;
			break;
		}
		int namelen = strlen(vde.name);
		size_t reclen = dirent_reclen(namelen, old);
		if (offset + reclen > bufcap) {
			/* 0 would read as end of directory */
			if (!total) total = -22;
			break;
		}

		int bad = dirent_fill(kbuf + offset, reclen, &vde, namelen, old);
		if (bad) { if (!total) total = bad; break; }
		offset += reclen;
		total  += (long)reclen;
		idx = vde.next_off;
	}

	f->pos = (off_t)idx;
	if (total > 0 && copy_to_user(buf, kbuf, offset) != 0) total = -14;
	if (total >= 0) vfs_file_accessed(f);   /* as Linux's iterate_dir */
	kfree(kbuf);
	fput(f);
	return total;
}

static long sys_getdents64(int fd, void *buf, size_t bufsize)
{
	return getdents_common(fd, buf, bufsize, 0);
}

#ifdef SYS_ARCH_GETDENTS   /* the old call, for the ABIs that keep it (asm/syscall_legacy.h) */
static long sys_getdents(int fd, void *buf, size_t bufsize)
{
	return getdents_common(fd, buf, bufsize, 1);
}
#endif

/* ── dup / fcntl ─────────────────────────────────────────── */

static long sys_dup(int oldfd)
{
	process_t  *p = task_current();
	vfs_file_t *f = fget_raw(p->fds, oldfd);
	if (!f) return -EBADF;
	int newfd = fd_alloc(p->fds, f);
	fput(f);
	if (newfd < 0) return -EMFILE;
	fd_set_cloexec(p->fds, newfd, 0);
	return newfd;
}

static long sys_dup2(int oldfd, int newfd)
{
	if (newfd < 0) return -EBADF;
	process_t *p = task_current();
	vfs_file_t *src = p->fds ? fget_raw(p->fds, oldfd) : NULL;
	if (!src) return -EBADF;
	if (oldfd == newfd) { fput(src); return newfd; }
	if (newfd >= p->fds->rlim_nofile) { fput(src); return -EBADF; }
	if (fd_get_raw(p->fds, newfd)) vfs_close(newfd);
	int r = fd_alloc_at(p->fds, src, newfd);
	fput(src);
	if (r < 0) return -EMFILE;
	fd_set_cloexec(p->fds, newfd, 0);
	return newfd;
}

static long sys_dup3(int oldfd, int newfd, int flags)
{
	if (oldfd == newfd || (flags & ~O_CLOEXEC)) return -EINVAL;
	long r = sys_dup2(oldfd, newfd);
	if (r >= 0) {
		process_t *p = task_current();
		fd_set_cloexec(p->fds, newfd, !!(flags & O_CLOEXEC));
	}
	return r;
}

#define F_DUPFD    0
#define F_GETFD    1
#define F_SETFD    2
#define F_GETFL    3
#define F_SETFL    4
#define SETFL_MASK (O_APPEND | O_NONBLOCK)   /* and O_ASYNC, by vfs_file_set_async */
#define F_DUPFD_CLOEXEC 1030
#define F_GETLK    5
#define F_SETLK    6
#define F_SETLKW   7
#define F_OFD_GETLK  36
#define F_OFD_SETLK  37
#define F_OFD_SETLKW 38
typedef struct { int16_t l_type; int16_t l_whence; int32_t _p; int64_t l_start; int64_t l_len; int32_t l_pid; int32_t _p2; } k_flock;
#define FD_CLOEXEC 1

/* Who-waits-for-whom for F_SETLKW, kept on the group leader (a record lock
 * belongs to the process). Linux posix_locks_deadlock follows it from the
 * holder; reaching the caller means the wait would never end. */
static void plock_wait_set(pid_t tgid, pid_t holder)
{
	process_t *q = proc_get(tgid);
	if (q) q->plock_wait = holder;
	proc_put(q);
}

static int plock_would_deadlock(pid_t me, pid_t holder)
{
	for (int i = 0; i < 16 && holder > 0; i++) {   /* Linux gives up after 10 */
		if (holder == me) return 1;
		process_t *q = proc_get(holder);
		pid_t next = q ? q->plock_wait : 0;
		proc_put(q);
		holder = next;
	}
	return 0;
}

/* The old struct flock of a 32-bit ABI: a 32-bit off_t, and on mips o32 l_sysid
 * and padding. Read into the 64-bit one; written back from it, EOVERFLOW when
 * the answer does not fit, as Linux's compat path. */
typedef struct {
	int16_t l_type, l_whence;
	int32_t l_start, l_len;
#ifdef ABI_FLOCK32_SYSID
	int32_t l_sysid;
#endif
	int32_t l_pid;
#ifdef ABI_FLOCK32_SYSID
	int32_t pad[4];
#endif
} k_flock32;

static int flock_in(k_flock *fl, uint64_t arg, int old32)
{
	if (!old32) return copy_from_user(fl, (const void *)arg, sizeof(*fl)) ? -EFAULT : 0;
	k_flock32 o;
	if (copy_from_user(&o, (const void *)arg, sizeof(o)) != 0) return -EFAULT;
	memset(fl, 0, sizeof(*fl));
	fl->l_type = o.l_type; fl->l_whence = o.l_whence;
	fl->l_start = o.l_start; fl->l_len = o.l_len; fl->l_pid = o.l_pid;
	return 0;
}

static int flock_out(uint64_t arg, const k_flock *fl, int old32)
{
	if (!old32) return copy_to_user((void *)arg, fl, sizeof(*fl)) ? -EFAULT : 0;
	if (fl->l_start != (int32_t)fl->l_start || fl->l_len != (int32_t)fl->l_len) return -EOVERFLOW;
	k_flock32 o = { .l_type = fl->l_type, .l_whence = fl->l_whence, .l_start = (int32_t)fl->l_start,
	                .l_len = (int32_t)fl->l_len, .l_pid = fl->l_pid };
	return copy_to_user((void *)arg, &o, sizeof(o)) ? -EFAULT : 0;
}

/* F_GETLK/F_SETLK/F_SETLKW and the F_OFD_ forms on a pinned file; old32: the
 * 32-bit off_t struct flock of the ABI (flock_in) */
static long fcntl_lock(vfs_file_t *f, int cmd, uint64_t arg, int old32)
{
	if (!f->inode) return -EBADF;
	k_flock fl;
	int fe = flock_in(&fl, arg, old32);
	if (fe) return fe;
	/* OFD locks belong to the open file, so a fork child or a dup shares them
	 * and a second open() of the same file conflicts even in one process. */
	int ofd = cmd >= F_OFD_GETLK;
	if (ofd && fl.l_pid != 0) return -EINVAL;
	if (ofd) cmd = (cmd == F_OFD_GETLK) ? F_GETLK : (cmd == F_OFD_SETLK) ? F_SETLK : F_SETLKW;
	if (fl.l_whence < 0 || fl.l_whence > 2 || fl.l_type < 0 || fl.l_type > 2) return -EINVAL;
	int64_t start = fl.l_start, end;
	/* an off_t that does not fit is EOVERFLOW, as on Linux; a wrapped sum
	 * would otherwise name some other range */
	if (fl.l_whence == 1 && __builtin_add_overflow(start, (int64_t)f->pos, &start)) return -EOVERFLOW;
	if (fl.l_whence == 2 && __builtin_add_overflow(start, (int64_t)f->inode->size, &start)) return -EOVERFLOW;
	if (fl.l_len == 0) end = 0x7FFFFFFFFFFFFFFFLL;
	else if (fl.l_len > 0) { if (__builtin_add_overflow(start, fl.l_len - 1, &end)) return -EOVERFLOW; }
	else { end = start - 1; if (__builtin_add_overflow(start, fl.l_len, &start)) return -EINVAL; } /* POSIX: range ends at start */
	if (start < 0 || end < start) return -EINVAL;
	/* a record lock belongs to the process, not the thread that took it (Linux:
	 * the files_struct). SQLite runs queries on worker threads; per-thread
	 * owners made VS Code's own threads lock each other out (SQLITE_BUSY). */
	long pid = ofd ? (long)(uintptr_t)f : (long)task_current()->tgid;
	if (cmd == F_GETLK) {
		int t = (fl.l_type == 1) ? 1 : 0; int64_t s = start, e = end; int hpid = 0;
		if (vfs_posix_getlk(f->inode, pid, &t, &s, &e, &hpid)) {
			fl.l_type = (int16_t)t; fl.l_start = s;
			fl.l_len  = (e == 0x7FFFFFFFFFFFFFFFLL) ? 0 : (e - s + 1);
			fl.l_pid  = hpid;
		} else {
			fl.l_type = 2; /* F_UNLCK: range is free */
		}
		return flock_out(arg, &fl, old32);
	}
	if (fl.l_type == 2) { vfs_posix_unlock(f->inode, pid, start, end); return 0; } /* F_UNLCK */
	int type = (fl.l_type == 1) ? 1 : 0;   /* F_WRLCK : F_RDLCK */
	pid_t me = task_current()->tgid;
	for (;;) {
		int r = vfs_posix_setlk(f->inode, pid, type, start, end);
		if (r == 0 || cmd != F_SETLKW) {   /* F_SETLK: EAGAIN on conflict */
			if (!ofd) plock_wait_set(me, 0);
			return r;
		}
		if (!ofd) {   /* OFD locks have no deadlock check, as on Linux */
			int t = type, holder = 0; int64_t s = start, e = end;
			vfs_posix_getlk(f->inode, pid, &t, &s, &e, &holder);
			if (plock_would_deadlock(me, holder)) { plock_wait_set(me, 0); return -EDEADLK; }
			plock_wait_set(me, holder);
		}
		yield();
		if (task_has_actionable_signal()) { if (!ofd) plock_wait_set(me, 0); return -EINTR; }
	}
}

#define F_SETOWN     8
#define F_GETOWN     9
#define F_SETSIG     10
#define F_GETSIG     11
#define F_SETOWN_EX  15
#define F_GETOWN_EX  16
#define F_SETLEASE   1024
#define F_GETLEASE   1025
static long dnotify_fcntl(vfs_file_t *f, unsigned long arg);   /* syscall_event.c */
#define F_NOTIFY     1026
#define F_SETPIPE_SZ 1031
#define F_GETPIPE_SZ 1032
#define F_ADD_SEALS  1033
#define F_GET_SEALS  1034
#define F_OWNER_TID  0
#define F_OWNER_PID  1
#define F_OWNER_PGRP 2

struct f_owner_ex { int type; int pid; };

/* Who an O_ASYNC file signals, and with what. Kept as global pids; read back as
 * the caller's namespace numbers them. */
static long fcntl_owner_file(vfs_file_t *f, int cmd, uint64_t arg)
{
	switch (cmd) {
	case F_SETOWN: {
		int v = (int)arg;
		if (v == 0) { f->owner = 0; return 0; }
		pid_t g = pid_from_user(v < 0 ? -v : v);
		if (!g) return -ESRCH;
		vfs_file_set_owner(f, v < 0 ? -g : g, v < 0 ? F_OWNER_PGRP : F_OWNER_PID);
		return 0;
	}
	case F_GETOWN:
		if (!f->owner) return 0;
		return f->owner > 0 ? pid_to_user(f->owner) : -pid_to_user(-f->owner);
	case F_SETSIG:
		if ((int)arg < 0 || (int)arg > NSIG) return -EINVAL;
		f->owner_sig = (int)arg;
		return 0;
	case F_GETSIG:
		return f->owner_sig;
	case F_SETOWN_EX: {
		struct f_owner_ex ex;
		if (copy_from_user(&ex, (const void *)arg, sizeof(ex)) != 0) return -EFAULT;
		if (ex.type != F_OWNER_TID && ex.type != F_OWNER_PID && ex.type != F_OWNER_PGRP) return -EINVAL;
		if (ex.pid == 0) { f->owner = 0; f->owner_type = ex.type; return 0; }
		pid_t g = pid_from_user(ex.pid < 0 ? -ex.pid : ex.pid);
		if (!g || ex.pid < 0) return -ESRCH;
		vfs_file_set_owner(f, ex.type == F_OWNER_PGRP ? -g : g, ex.type);
		return 0;
	}
	case F_GETOWN_EX: {
		struct f_owner_ex ex = { f->owner ? f->owner_type : F_OWNER_PID, 0 };
		if (f->owner) ex.pid = pid_to_user(f->owner > 0 ? f->owner : -f->owner);
		return copy_to_user((void *)arg, &ex, sizeof(ex)) ? -EFAULT : 0;
	}
	}
	return -EINVAL;
}

static long fcntl_owner(int fd, int cmd, uint64_t arg)
{
	vfs_file_t *f = fget(task_current()->fds, fd);   /* held across the copies */
	if (!f) return -EBADF;
	long r = fcntl_owner_file(f, cmd, arg);
	fput(f);
	return r;
}

/* F_SETLEASE / F_GETLEASE (kernel/vfs.c keeps and breaks them). Taking one
 * needs the file's owner or CAP_LEASE, as Linux. */
static long fcntl_lease(int fd, int cmd, uint64_t arg)
{
	process_t *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);   /* pinned: a sibling close must not free it */
	if (!f) return -EBADF;
	long r;
	if (cmd == F_GETLEASE) r = vfs_lease_get(f);
	else if (!f->inode || !S_ISREG(f->inode->mode)) r = -EINVAL;
	else if ((int)arg != 2 && task_fsuid(p) != f->inode->uid && !capable_task(p, CAP_LEASE)) r = -EACCES;
	else r = vfs_lease_set(f, (int)arg);
	fput(f);
	return r;
}

/* The ABI's fcntl number as the generic one (asm/fcntl.h names where it differs:
 * mips); -1 for a number the ABI does not have. *old32: a lock command taking the
 * 32-bit off_t struct flock. */
static int fcntl_cmd_generic(int cmd, int *old32)
{
	*old32 = 0;
#ifdef ABI_F_GETLK64
	if (cmd == ABI_F_GETLK64)  return F_GETLK;
	if (cmd == ABI_F_SETLK64)  return F_SETLK;
	if (cmd == ABI_F_SETLKW64) return F_SETLKW;
#endif
#ifdef ABI_F_GETLK
	if (cmd == ABI_F_GETLK) { *old32 = ABI_FLOCK32; return F_GETLK; }
	if (cmd == F_SETLK || cmd == F_SETLKW) { *old32 = ABI_FLOCK32; return cmd; }
	if (cmd == F_GETLK) return -1;
#endif
#ifdef ABI_F_SETOWN
	if (cmd == ABI_F_SETOWN) return F_SETOWN;
	if (cmd == ABI_F_GETOWN) return F_GETOWN;
	if (cmd == F_SETOWN || cmd == F_GETOWN) return -1;
#endif
	return cmd;
}

/* memfd seals, as Linux's memfd_fcntl: a memfd only (EINVAL elsewhere); adding
 * needs the file open for writing (EPERM) and no F_SEAL_SEAL yet (EPERM), and
 * F_SEAL_WRITE none of it mapped shared and writable (EBUSY). */
#define F_SEAL_SEAL_  0x0001
#define F_SEAL_ALL_   0x003f   /* SEAL, SHRINK, GROW, WRITE, FUTURE_WRITE, EXEC */
static long fcntl_seals(process_t *p, int fd, int cmd, unsigned long arg)
{
	vfs_file_t *f = fget(p->fds, fd);
	if (!f) return -EBADF;
	vfs_inode_t *in = f->inode;
	long r;
	if (!in || !in->memfd) r = -EINVAL;
	else if (cmd == F_GET_SEALS) r = (long)__atomic_load_n(&in->seals, __ATOMIC_ACQUIRE);
	else if (arg & ~(unsigned long)F_SEAL_ALL_) r = -EINVAL;
	else if ((f->flags & 3) == O_RDONLY) r = -EPERM;
	else if (in->seals & F_SEAL_SEAL_) r = -EPERM;
	else if ((arg & 0x0008 /* F_SEAL_WRITE */) && vm_file_shared_writable(in)) r = -EBUSY;
	else { __atomic_or_fetch(&in->seals, (uint32_t)arg, __ATOMIC_ACQ_REL); r = 0; }
	fput(f);
	return r;
}

static long sys_fcntl(int fd, int cmd, uint64_t arg)
{
	process_t  *p = task_current();
	int old32;
	cmd = fcntl_cmd_generic(cmd, &old32);
	if (cmd < 0) return -EINVAL;
	/* on an O_PATH descriptor only the descriptor commands work (Linux) */
	if (cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC && cmd != F_GETFD && cmd != F_SETFD &&
	    cmd != F_GETFL) {
		vfs_file_t *pf = fd_get_raw(p->fds, fd);
		if (pf && (pf->flags & O_PATH)) return -EBADF;
	}
	switch (cmd) {
	case F_DUPFD:
	case F_DUPFD_CLOEXEC: {
		/* dup to first fd >= arg */
		if ((int)arg < 0) return -EINVAL;
		vfs_file_t *f = fget_raw(p->fds, fd);
		if (!f) return -EBADF;
		int nfd = fd_alloc_from(p->fds, f, (int)arg);
		fput(f);
		if (nfd < 0) return -EMFILE;
		if (cmd == F_DUPFD_CLOEXEC) fd_set_cloexec(p->fds, nfd, 1);
		return nfd;
	}
	case F_GETFD: {
		vfs_file_t *f = fd_get_raw(p->fds, fd);
		if (!f) return -EBADF;
		return fd_is_cloexec(p->fds, fd) ? FD_CLOEXEC : 0;
	}
	case F_SETFD: {
		if (!fd_get_raw(p->fds, fd)) return -EBADF;
		fd_set_cloexec(p->fds, fd, !!(arg & FD_CLOEXEC));
		return 0;
	}
	case F_GETFL: {
		vfs_file_t *f = fd_get_raw(p->fds, fd);
		return f ? (long)f->flags : -9;
	}
	case F_SETFL: {
		vfs_file_t *f = fget_raw(p->fds, fd);
		if (!f) return -EBADF;
		/* the access mode is fixed at open: pipe_close keys off it to tell a
		 * reader from a writer */
		f->flags = (f->flags & ~SETFL_MASK) | ((int)arg & SETFL_MASK);
		vfs_file_set_async(f, ((int)arg & O_ASYNC) != 0);   /* where it cannot be: ignored, as Linux */
		fput(f);
		return 0;
	}
	case F_GETLK:
	case F_SETLK:
	case F_SETLKW:
	case F_OFD_GETLK: case F_OFD_SETLK: case F_OFD_SETLKW: {
		/* pinned: F_SETLKW sleeps, and a sibling close() must not free the
		 * file under it (an OFD lock taken after that would outlive it) */
		vfs_file_t *f = fget_raw(p->fds, fd);
		if (!f) return -EBADF;
		long r = fcntl_lock(f, cmd, arg, old32);
		fput(f);
		return r;
	}
	case F_SETOWN: case F_GETOWN: case F_SETSIG: case F_GETSIG:
	case F_SETOWN_EX: case F_GETOWN_EX:
		return fcntl_owner(fd, cmd, arg);
	case F_SETLEASE: case F_GETLEASE:
		return fcntl_lease(fd, cmd, arg);
	case F_GETPIPE_SZ: case F_SETPIPE_SZ: {
		vfs_file_t *f = fget_raw(p->fds, fd);
		if (!f) return -EBADF;
		long r = pipe_fcntl_size(f, cmd == F_SETPIPE_SZ, arg);
		fput(f);
		return r;
	}
	case F_NOTIFY: {
		vfs_file_t *f = fget_raw(p->fds, fd);
		if (!f) return -EBADF;
		long r = (f->flags & O_PATH) ? -EBADF : dnotify_fcntl(f, arg);
		fput(f);
		return r;
	}
	case F_ADD_SEALS: case F_GET_SEALS: return fcntl_seals(p, fd, cmd, arg);
	default: return fd_get_raw(p->fds, fd) ? -22 : -9;
	}
}

/* ── chdir / getcwd ──────────────────────────────────────── */

/* Lexically collapse "." and ".." in an absolute path (no dentry/mount walk —
 * the previous tree walk relied on parent linkage that resolved dentries don't
 * always have, so chdir into a plain dir could leave cwd at "/"). */
static void path_normalize(char *path)
{
	char *buf = kmalloc(PATH_MAX);
	if (!buf) return;
	int n = 0;
	const char *s = path;
	while (*s) {
		while (*s == '/') s++;
		if (!*s) break;
		const char *comp = s;
		while (*s && *s != '/') s++;
		int len = (int)(s - comp);
		if (len == 1 && comp[0] == '.') continue;
		if (len == 2 && comp[0] == '.' && comp[1] == '.') {
			while (n > 0 && buf[n - 1] != '/') n--;   /* drop last component */
			if (n > 0) n--;                            /* drop its leading slash */
			continue;
		}
		if (n + 1 + len >= PATH_MAX) break;
		buf[n++] = '/';
		memcpy(buf + n, comp, (size_t)len);
		n += len;
	}
	if (n == 0) buf[n++] = '/';
	buf[n] = '\0';
	memcpy(path, buf, (size_t)(n + 1));
	kfree(buf);
}

static long sys_chdir(const char *path)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, -100 /*AT_FDCWD*/, path);
	if (r) return r;
	vfs_stat_t st;
	if (vfs_stat(kp, &st) != 0) return -ENOENT;
	if (!S_ISDIR(st.mode)) return -ENOTDIR;
	path_normalize(kp);
	process_t *p = task_current();
	if (access_check(kp, 1, AT_EACCESS)) return -EACCES;
	/* the working directory is where the walk ended, links resolved, as Linux:
	 * a chdir through a link to a directory read back the link's path in
	 * getcwd (LTP getcwd03) */
	PATHBUF(real);
	if (real && vfs_real_path(kp, real) == 0) return fs_set_cwd(p->fs, real);
	return fs_set_cwd(p->fs, kp);
}

static long sys_chroot(const char *path)
{
	process_t *p = task_current();
	/* in the caller's own user namespace, as Linux: a rootless sandbox may
	 * chroot (its paths stay under the old root; setuid there is inert) */
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, -100 /*AT_FDCWD*/, path);
	if (r) return r;
	vfs_dentry_t *d = vfs_dentry_resolve(kp);
	if (!d || !d->inode) return -ENOENT;
	if (!S_ISDIR(d->inode->mode)) return -ENOTDIR;
	/* the path, then search permission on it, then the capability, as Linux's
	 * ksys_chroot (LTP chroot04: EPERM before EACCES) */
	if (access_check(kp, 1, AT_EACCESS)) return -EACCES;
	if (!capable_own_ns((struct process *)p, CAP_SYS_CHROOT)) return -EPERM;
	/* a generated directory has no dentry to hold: an empty root stands in */
	if (vfs_dentry_is_volatile(d)) d = vfs_empty_root();
	if (!vfs_root_get(d)) return -ENOENT;   /* removed meanwhile */
	/* The cwd is a path under the root. One inside the new root stays where it
	 * is, named from there; one outside becomes "/", so that nothing out of the
	 * jail is reached through it (Linux leaves such a cwd outside). Shared under
	 * CLONE_FS: the tasks sharing it move with it, as on Linux. */
	const char *cwd = "/";
	fs_path_t *was = fs_cwd_get(p->fs);
	PATHBUF(real);
	if (real && vfs_real_path(kp, real) == 0) {
		size_t n = strlen(real);
		if (n == 1) n = 0;   /* "/" itself */
		if (strncmp(was->s, real, n) == 0 && was->s[n] == '/') cwd = was->s + n;
	}
	vfs_dentry_t *old = p->fs->root;
	p->fs->root = d;
	vfs_root_put(old);
	long ret = fs_set_cwd(p->fs, cwd);
	fs_path_put(was);
	return ret;
}

static long sys_pivot_root(const char *new_root, const char *put_old)
{
	process_t *p = task_current();
	if (!capable_own_ns(p, CAP_SYS_ADMIN)) return -EPERM;   /* Linux: CAP_SYS_ADMIN, not uid 0 */
	if (p->landlock) return -EPERM;   /* Landlock: as mount */
	char *knew = kmalloc(PATH_MAX);
	if (!knew) return -ENOMEM;
	char *kold = kmalloc(PATH_MAX);
	if (!kold) { kfree(knew); return -ENOMEM; }
	long ret = 0;
	int rr;
	if ((rr = resolve_path(knew, -100, new_root)) || (rr = resolve_path(kold, -100, put_old))) {
		ret = rr; goto pr_out;
	}
	vfs_dentry_t *dn = vfs_dentry_resolve(knew);
	if (!dn || !dn->inode) { ret = -2; goto pr_out; }          /* ENOENT */
	if (!S_ISDIR(dn->inode->mode)) { ret = -20; goto pr_out; } /* ENOTDIR */
	if (vfs_dentry_is_volatile(dn)) { ret = -22; goto pr_out; } /* p->root outlives it */
	vfs_dentry_t *dold = vfs_dentry_resolve(kold);
	if (!dold || !dold->inode || !S_ISDIR(dold->inode->mode)) { ret = -22; goto pr_out; }
	/* put_old must lie at or under new_root (as Linux requires) */
	size_t nl = strlen(knew);
	if (strncmp(kold, knew, nl) != 0 || (kold[nl] != '/' && kold[nl] != '\0')) {
		ret = -22; goto pr_out;
	}
	/* Switch the caller's root to new_root. Children inherit it, so an init that
	 * pivot_roots and then execs the real init moves the whole process tree to
	 * the new root without global mount-tree surgery (initramfs→disk switch). */
	if (!vfs_root_get(dn)) { ret = -2; goto pr_out; }   /* removed meanwhile */
	vfs_dentry_t *old_root = p->fs->root;
	vfs_pivot_paths(old_root, dn, knew, kold);
	mnt_ns_set_root(current_mnt_ns(), dn);   /* where setns() into it puts a task */
	p->fs->root = dn;
	vfs_root_put(old_root);
	ret = fs_set_cwd(p->fs, "/");
pr_out:
	kfree(knew); kfree(kold);
	return ret;
}

/* As Linux: a size too small is ERANGE whatever the buffer (0 too, and NULL),
 * only then a bad buffer EFAULT (LTP getcwd01 got EFAULT for both). */
static long sys_getcwd(char *buf, size_t size)
{
	fs_path_t *cwd = fs_cwd_get(task_current()->fs);
	int n = strlen(cwd->s);
	long r = (size_t)(n + 1) > size ? -34                         /* ERANGE */
	       : copy_to_user(buf, cwd->s, n + 1) != 0 ? -14 : (long)(n + 1);
	fs_path_put(cwd);
	return r;
}

/* ── process info ────────────────────────────────────────── */

static long sys_getuid(void)  { return (long)from_kuid(current_user_ns(), task_current()->uid); }
static long sys_geteuid(void) { return (long)from_kuid(current_user_ns(), task_current()->euid); }
static long sys_getgid(void)  { return (long)from_kgid(current_user_ns(), task_current()->gid); }
static long sys_getegid(void) { return (long)from_kgid(current_user_ns(), task_current()->egid); }
static long sys_getppid(void)
{
	process_t *p = task_current();
	pid_namespace_t *ns = current_pid_ns();
	uint64_t f = spin_lock_irq(&sched_lock);
	long r = (long)task_pid_nr_ns(proc_find_locked(p->ppid), ns);   /* 0 for none */
	spin_unlock_irq(&sched_lock, f);
	return r;
}
static long sys_gettid(void)  { return (long)task_vpid(task_current()); }
static long sys_getgroups(int size, gid_t *list) {
	process_t *p = task_current();
	int n = p->ngroups;
	if (size == 0) return n;
	if (size < n) return -EINVAL;
	if (!access_ok(list, (size_t)n * sizeof(gid_t))) return -EFAULT;
	for (int i = 0; i < n; i++) {
		gid_t g = from_kgid(current_user_ns(), p->groups[i]);   /* stored as kgids */
		if (copy_to_user(list + i, &g, sizeof(g))) return -EFAULT;
	}
	return n;
}

static void gid_sift(gid_t *a, int i, int n)
{
	for (int c; (c = 2 * i + 1) < n; i = c) {
		if (c + 1 < n && a[c + 1] > a[c]) c++;
		if (a[i] >= a[c]) return;
		gid_t t = a[i]; a[i] = a[c]; a[c] = t;
	}
}

/* heap sort: n is the caller's, up to 65536 in any order */
static void gid_sort(gid_t *a, int n)
{
	for (int i = n / 2; i-- > 0; ) gid_sift(a, i, n);
	while (--n > 0) {
		gid_t t = a[0]; a[0] = a[n]; a[n] = t;
		gid_sift(a, 0, n);
	}
}

/* list: size ids of idsz bytes, 4 or an older call's 2 */
static long setgroups_from(int size, const void *list, size_t idsz)
{
	process_t *p = task_current();
	/* CAP_SETGID in the caller's user namespace, as Linux's may_setgroups; it
	 * asked euid == 0, so a root that dropped the capability kept the right and
	 * a process holding it under another uid (setpriv --reuid, --clear-groups)
	 * was refused. In a user namespace the gid_map must be written and
	 * setgroups not denied, and each gid is stored as the kgid it maps to
	 * (EINVAL if it maps to none), as Linux's userns_may_setgroups and
	 * make_kgid: the groups count in permission checks as kgids. */
	if (!user_ns_may_setgroups(p)) return -EPERM;
	if (size < 0 || size > NGROUPS_MAX) return -EINVAL;
	group_list_t *l = NULL;
	if (size) {
		if (!(l = kmalloc(sizeof(*l) + (size_t)size * sizeof(gid_t)))) return -ENOMEM;
		l->refs = 1;
		l->n = size;
		long r = copy_from_user(l->gid, list, (size_t)size * idsz) ? -EFAULT : 0;
		if (idsz == 2) {   /* widened in place, from the last one down; 65535 is -1, which is nobody */
			const uint16_t *g = (const uint16_t *)l->gid;
			for (int i = size; i-- > 0; ) l->gid[i] = g[i] == 0xffff ? (gid_t)-1 : g[i];
		}
		for (int i = 0; !r && i < size; i++) {
			l->gid[i] = make_kgid(current_user_ns(), l->gid[i]);
			if (l->gid[i] == (gid_t)-1) r = -EINVAL;
		}
		if (r) { kfree(l); return r; }
		gid_sort(l->gid, size);   /* groups_has searches it; getgroups shows this order, as on Linux */
	}
	groups_set(p, l);
	return 0;
}

static long sys_setgroups(int size, const gid_t *list) { return setgroups_from(size, list, sizeof *list); }

/* RLIMIT_NOFILE's hard default: 4096, as Linux INR_OPEN_MAX (the soft one is
 * FD_MAX, 1024 as INR_OPEN_CUR). It was FD_MAX too, so no unprivileged program
 * could raise its own soft limit (LTP pipe15 wants 2051 and stopped at TCONF). */
#define NOFILE_HARD_DEFAULT (FD_MAX > 4096 ? FD_MAX : 4096)

/* seed per-process rlimits on first use, Linux's defaults: infinite except
 * NOFILE (FD_MAX soft, NOFILE_HARD_DEFAULT hard), the stack's soft limit (8 MB),
 * MEMLOCK (8 MB; root is not held to it), MSGQUEUE (819200) and NICE and RTPRIO (0: raising a
 * priority takes CAP_SYS_NICE, as it always did here; the file said unlimited) */
static void rlimit_seed(process_t *p)
{
	if (p->rlim_set) return;
	for (int i = 0; i < RLIM_NLIMITS; i++) { p->rlim_cur[i] = RLIM_INFINITY; p->rlim_max[i] = RLIM_INFINITY; }
	p->rlim_cur[RLIMIT_NOFILE] = FD_MAX;
	p->rlim_max[RLIMIT_NOFILE] = NOFILE_HARD_DEFAULT;
	p->rlim_cur[RLIMIT_STACK]  = RLIMIT_STACK_DEFAULT;
	p->rlim_cur[RLIMIT_MEMLOCK] = p->rlim_max[RLIMIT_MEMLOCK] = RLIMIT_MEMLOCK_DEFAULT;
	p->rlim_cur[RLIMIT_MSGQUEUE] = p->rlim_max[RLIMIT_MSGQUEUE] = RLIMIT_MSGQUEUE_DEFAULT;
	p->rlim_cur[RLIMIT_NICE]   = p->rlim_max[RLIMIT_NICE]   = 0;
	p->rlim_cur[RLIMIT_RTPRIO] = p->rlim_max[RLIMIT_RTPRIO] = 0;
	/* the queued-signal cap the kernel applies, shown as the limit it is */
	p->rlim_cur[RLIMIT_SIGPENDING] = p->rlim_max[RLIMIT_SIGPENDING] = SIGQUEUE_MAX;
	if (p->fds) p->rlim_cur[RLIMIT_NOFILE] = p->fds->rlim_nofile;
	p->rlim_set = 1;
}

int fs_nr_open = 1048576;

void rlimit_get(process_t *p, int res, uint64_t *cur, uint64_t *max)
{
	rlimit_seed(p);
	*cur = p->rlim_cur[res];
	*max = p->rlim_max[res];
}

int rlimit_nice_ok(process_t *p, int nice)
{
	rlimit_seed(p);
	return (uint64_t)(20 - nice) <= p->rlim_cur[RLIMIT_NICE];
}

int rlimit_rt_ok(process_t *p, int policy, int prio)
{
	rlimit_seed(p);
	uint64_t rl = p->rlim_cur[RLIMIT_RTPRIO];
	if (policy != p->sched_policy && !rl) return 0;
	if (prio > p->rt_priority && (uint64_t)prio > rl) return 0;
	return 1;
}

void ptimer_rlimit_kick(void);   /* sys/syscall_timer.c: it watches RLIMIT_CPU */

static long do_setrlimit(process_t *p, int res, uint64_t cur, uint64_t max)
{
	if (res < 0 || res >= RLIM_NLIMITS) return -EINVAL;
	rlimit_seed(p);
	if (max != RLIM_INFINITY && cur > max) return -EINVAL;
	/* no file limit above nr_open, root's neither, as Linux (LTP setrlimit03
	 * set 1048577 and RLIM_INFINITY) */
	if (res == RLIMIT_NOFILE && max > (uint64_t)fs_nr_open) return -EPERM;
	/* raising the hard limit needs privilege; RLIM_INFINITY is the top value, so
	 * lowering from it is always allowed. The caller's, not the target's, for
	 * prlimit on another task. */
	if (max > p->rlim_max[res] && !capable_task(task_current(), CAP_SYS_RESOURCE))   /* raising the hard limit */
		return -EPERM;
	p->rlim_cur[res] = cur;
	p->rlim_max[res] = max;
	if (res == RLIMIT_NOFILE && p->fds) {
		int n = (cur == RLIM_INFINITY || cur > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int)cur;
		p->fds->rlim_nofile = n;
	}
	rlimit_store_group(p);   /* the group's limit, not this thread's */
	if (res == RLIMIT_CPU && cur != RLIM_INFINITY) ptimer_rlimit_kick();
	return 0;
}

/* struct rlimit is two longs of the ABI: a limit that does not fit reads as none */
static unsigned long rlim_out(uint64_t v) { return v >= ARCH_RLIM_INFINITY ? ARCH_RLIM_INFINITY : (unsigned long)v; }
static uint64_t rlim_in(unsigned long v) { return v >= ARCH_RLIM_INFINITY ? RLIM_INFINITY : v; }

static long sys_getrlimit(int res, void *rlim) {
	unsigned long pair[2];
	if (!access_ok(rlim, sizeof pair)) return -EFAULT;
	if (res < 0 || res >= RLIM_NLIMITS) return -EINVAL;
	process_t *p = task_current();
	rlimit_seed(p);
	pair[0] = rlim_out(p->rlim_cur[res]);
	pair[1] = rlim_out(p->rlim_max[res]);
	return copy_to_user(rlim, pair, sizeof pair) == 0 ? 0 : -14;
}
static long sys_setrlimit(int res, const void *rlim) {
	unsigned long pair[2];
	if (!access_ok(rlim, sizeof pair) || copy_from_user(pair, rlim, sizeof pair)) return -EFAULT;
	return do_setrlimit(task_current(), res, rlim_in(pair[0]), rlim_in(pair[1]));
}
static long sys_getpgrp(void) { return (long)pid_to_user(task_current()->pgrp); }
static long sys_getpgid(pid_t pid) {
	process_t *p = pid ? proc_get_user(pid) : task_current();
	long r = p ? (long)pid_to_user(p->pgrp) : -3;
	if (pid) proc_put(p);
	return r;
}
static long sys_getsid(pid_t pid) {
	process_t *p = pid ? proc_get_user(pid) : task_current();
	long r = p ? (long)pid_to_user(p->sid) : -3;
	if (pid) proc_put(p);
	return r;
}
/* POSIX: a process group leader cannot start a session (EPERM): its group's
 * members would be left in a group whose id is now another session's. Any
 * process whose pgrp is the caller's pid makes the caller one, as on Linux. */
static long sys_setsid(void) {
	process_t *p = task_current();
	/* init boots in group 1 but in no session (sid 0), where Linux has it in
	 * group 0: its first setsid (systemd makes one) is no leader's */
	int boot_init = p->pid == 1 && p->sid == 0;
	if (!boot_init && task_pgrp_exists((pid_t)p->pid)) return -EPERM;
	p->pgrp = (pid_t)p->pid;
	p->sid  = (pid_t)p->pid;
	p->ctty = NULL;
	p->ctty_fops = NULL;
	return (long)task_vpid(p);
}
/* POSIX: only the caller or a child in its session, never a session leader, and
 * only into a group of that session. */
static long sys_setpgid(pid_t pid, pid_t pgid) {
	process_t *cur = task_current();
	if (pgid < 0) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : cur;
	if (!p) return -ESRCH;
	process_t *par = proc_get(p->ppid);
	pid_t pgrp = pgid ? pid_from_user(pgid) : (pid_t)p->pid;
	long r = 0;
	/* Linux's order: not the caller or its child ESRCH; a child in another
	 * session EPERM, one that has run exec EACCES (LTP setpgid03); a session
	 * leader EPERM */
	int child = p->tgid != cur->tgid;
	if (child && (!par || par->tgid != cur->tgid))
		r = -3;
	else if (p->sid != cur->sid)
		r = -1;
	else if (child && p->execed)
		r = -EACCES;
	else if (p->sid == (pid_t)p->pid)
		r = -1;
	else if (pgrp != (pid_t)p->pid && (!pgrp || !task_pgrp_in_session(pgrp, p->sid)))
		r = -1;
	else
		p->pgrp = pgrp;
	proc_put(par);
	if (pid) proc_put(p);
	return r;
}
/* set*id: a process may move among the ids it holds; any other id takes
 * CAP_SETUID / CAP_SETGID (capable_setid), whatever the current ids are. The
 * ids come in as the caller's user namespace names them and are held as
 * kuids (uid_from_user, as Linux's make_kuid; one it does not map is EINVAL),
 * and go out through from_kuid. */
static int uid_held(const process_t *p, uid_t id)
{
	return id == p->uid || id == p->euid || id == p->suid;
}

static int gid_held(const process_t *p, gid_t id)
{
	return id == p->gid || id == p->egid || id == p->sgid;
}

static int may_take_uid(process_t *p, uid_t id)
{
	return uid_held(p, id) || capable_setid((struct process *)p, CAP_SETUID, id);
}

static int may_take_gid(process_t *p, gid_t id)
{
	return gid_held(p, id) || capable_setid((struct process *)p, CAP_SETGID, id);
}

/* The ids an identity change is judged by (Linux commit_creds). */
typedef struct { uid_t euid, fsuid; gid_t egid, fsgid; } setid_old_t;

static setid_old_t setid_save(const process_t *p)
{
	setid_old_t o = { p->euid, task_fsuid((const struct process *)p), p->egid, task_fsgid((const struct process *)p) };
	return o;
}

/* Linux commit_creds: a task whose effective or filesystem uid or gid changed
 * is no longer dumpable (dumpable = fs.suid_dumpable, 0 by default); the same
 * ids again change nothing. The task may still hold what its old identity
 * opened or read (root's secret before a drop to a user), and dumpable is what
 * ptrace_may_access goes by: ptrace, process_vm_*, /proc/<pid>/fd, mem, maps.
 * Without this the user it became could attach to it and take them. exec sets
 * dumpable again (exec_switch_vm). */
static void setid_dumpable(process_t *p, setid_old_t o)
{
	if (o.euid != p->euid || o.egid != p->egid ||
	    o.fsuid != task_fsuid((const struct process *)p) || o.fsgid != task_fsgid((const struct process *)p)) {
		task_set_dumpable(p, suid_dumpable);
		/* and, as commit_creds, the parent-death signal is dropped: it was
		 * asked for by the old identity, and the parent may be another user's */
		p->pdeathsig = 0;
	}
}

/* Linux __sys_setuid: with CAP_SETUID all of r/e/s; else only the effective
 * uid, and only to the real or saved one. */
static long sys_setuid(uid_t uid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	uid_t old_euid = p->euid;
	int was_priv = cred_has_root(p);
	uid_t old_ruid = p->uid;
	if (uid == (uid_t)-1 || uid_from_user(&uid)) return -EINVAL;   /* the caller's uid, as a kuid */
	if (capable_setid((struct process *)p, CAP_SETUID, uid)) {
		p->uid = p->euid = p->suid = uid;
		cred_nproc_charge(p, old_ruid);
	} else if (uid == p->uid || uid == p->suid) {
		p->euid = uid;
	} else {
		return -EPERM;
	}
	p->fs_uid_set = 0;   /* the fsuid follows the euid again */
	cred_setxuid_fixup(p, was_priv, old_euid);
	setid_dumpable(p, old);
	return 0;
}

static long sys_setgid(gid_t gid)
{
	process_t *p = task_current();
	setid_old_t old = setid_save(p);
	if (gid == (gid_t)-1 || gid_from_user(&gid)) return -EINVAL;
	if (capable_setid((struct process *)p, CAP_SETGID, gid)) {
		p->gid = p->egid = p->sgid = gid;
	} else if (gid == p->gid || gid == p->sgid) {
		p->egid = gid;
	} else {
		return -EPERM;
	}
	p->fs_gid_set = 0;
	setid_dumpable(p, old);
	return 0;
}

/* PRIO_PROCESS with a pid acts on that process, and only if the caller may
 * control it (task_may_control: not a setuid program the caller started).
 * PRIO_PGRP and PRIO_USER go to task_prio_many (every member; who 0 = the
 * caller's own group or real uid): they acted on the caller alone, so a
 * setpriority on another group said ESRCH (LTP setpriority01). */
static process_t *prio_target(int which, int who, int *err)
{
	process_t *cur = task_current();
	*err = 0;
	if (which < 0 || which > 2) { *err = -22; return NULL; }
	if (who == 0) return cur;
	if (which == 0) {
		process_t *t = proc_get_user(who);
		if (!t) { *err = -3; return NULL; }                  /* ESRCH */
		if (t == cur) proc_put(t);   /* callers hold a reference only on others */
		return t;
	}
	*err = -3;
	return NULL;
}

static uint32_t prio_key(int which, int who)
{
	process_t *cur = task_current();
	if (who) return (uint32_t)who;
	return which == 1 ? (uint32_t)cur->pgrp : (uint32_t)cur->uid;
}

static long sys_getpriority(int which, int who)
{
	if (which == 1 || which == 2) {
		long best = 0;
		int e = task_prio_many(task_current(), which, prio_key(which, who), 0, 0, 0, 0, &best);
		return e ? e : best;
	}
	int err;
	process_t *t = prio_target(which, who, &err);
	if (!t) return err;
	long r = 20 - t->nice;  /* POSIX: returns 20 - nice */
	if (t != task_current()) proc_put(t);
	return r;
}
static long sys_setpriority(int which, int who, int prio)
{
	/* the raw nice value: only getpriority applies the 20-nice offset */
	int nice = prio;
	if (nice < -20) nice = -20;
	if (nice >  19) nice =  19;
	process_t *cur = task_current();
	if (which == 1 || which == 2) {
		int cap = capable_task(cur, CAP_SYS_NICE);
		return task_prio_many(cur, which, prio_key(which, who), 1, nice, cap, cap, NULL);
	}
	int err;
	process_t *t = prio_target(which, who, &err);
	if (!t) return err;
	long r = 0;
	if (t != cur && !task_may_control(t, CAP_SYS_NICE)) r = -1;                   /* EPERM */
	else if (nice < t->nice && !capable_task(cur, CAP_SYS_NICE) && !rlimit_nice_ok(t, nice)) r = -13;   /* EACCES */
	else t->nice = nice;
	if (t != cur) proc_put(t);
	return r;
}

/* stack_t as the ABI lays it out. mips puts ss_size before ss_flags: read as
 * the generic one, a 64 KB stack's size came out as its flags and every
 * sigaltstack said ENOMEM on the modem. */
typedef struct {
	void   *ss_sp;
#ifdef ARCH_STACK_T_SIZE_FIRST
	size_t  ss_size;
	int     ss_flags;
#else
	int     ss_flags;
	size_t  ss_size;
#endif
} abi_stack_t;

static long sys_sigaltstack(const stack_t *uss_, stack_t *uoss_, uint64_t usp)
{
	const abi_stack_t *uss = (const abi_stack_t *)uss_;
	abi_stack_t *uoss = (abi_stack_t *)uoss_;
	process_t *p = task_current();
	uint64_t lo = (uint64_t)p->altstack.ss_sp;
	int on = p->altstack.ss_size && usp >= lo && usp - lo < p->altstack.ss_size;
	if (uoss) {
		abi_stack_t o;
		memset(&o, 0, sizeof o);
		o.ss_sp = p->altstack.ss_sp;
		o.ss_size = p->altstack.ss_size;
		o.ss_flags = on ? SS_ONSTACK : (o.ss_size ? 0 : SS_DISABLE);
		if (copy_to_user(uoss, &o, sizeof o) != 0)
			return -EFAULT;
	}
	if (uss) {
		abi_stack_t us;
		if (copy_from_user(&us, uss, sizeof us) != 0)
			return -EFAULT;
		stack_t ss = { .ss_sp = us.ss_sp, .ss_flags = us.ss_flags, .ss_size = us.ss_size };
		return sig_altstack_set(p, &ss, usp);
	}
	return 0;
}
static long sys_umask(mode_t mask)
{
	process_t *p = task_current();
	mode_t old = p->fs->umask;
	p->fs->umask = mask & 0777;
	return (long)old;
}

