/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── file handles: name_to_handle_at, open_by_handle_at ─────
 *
 * Linux names a file by a handle its filesystem makes (export operations):
 * struct file_handle { u32 handle_bytes; int handle_type; u8 f_handle[]; }.
 * name_to_handle_at fills one and the mount ID (/proc/self/mountinfo's first
 * column); open_by_handle_at, for a holder of CAP_DAC_READ_SEARCH, opens what a
 * handle names on the filesystem of a given mount. systemd uses the pair to
 * tell mounts apart and to name cgroups by ID.
 *
 * The handles are Linux's own layouts, so a tool that looks inside one (to read
 * a cgroup ID) finds what it expects:
 *   ext2/3/4  type 1 (FILEID_INO32_GEN), 8 bytes: inode number, generation
 *   tmpfs     type 1, 12 bytes: generation, inode number low, high (shmem)
 *   cgroup2   type 0xfe (FILEID_KERNFS), 8 bytes: the 64-bit cgroup ID, which
 *             is also its directory's st_ino
 * Any other filesystem has none (EOPNOTSUPP), except with AT_HANDLE_FID: an
 * identifier only, never opened, type 0x81 (FILEID_INO64_GEN), 12 bytes.
 *
 * Ranix keeps its files by path, so opening a handle finds the path: from the
 * mount's root, a walk of its directories for the entry with that inode number
 * (readdir gives it, no inode is read), which stays on that mount. A name no
 * longer there, or an inode number now another file's (its generation differs),
 * is ESTALE, as Linux says of a deleted inode. The open is then an ordinary
 * open of that path, so the file has the one in-core inode every other open of
 * it shares, and a directory opened so has a path openat can start from. */

#define MAX_HANDLE_SZ     128
#define AT_HANDLE_FID     0x200    /* an identifier, never to be opened (shares AT_REMOVEDIR's bit) */
#define FILEID_INO32_GEN  1
#define FILEID_INO32_GEN_PARENT 2
#define FILEID_INO64_GEN  0x81
#define FILEID_KERNFS     0xfe
#define FILEID_INVALID    0xff

typedef struct { uint32_t handle_bytes; int32_t handle_type; } fh_head_t;

enum { FH_NONE, FH_EXT, FH_SHMEM, FH_KERNFS };

/* the handle layout a filesystem has (Linux: its export operations) */
static int fh_kind(const char *fstype)
{
	if (!fstype) return FH_NONE;
	if (!strcmp(fstype, "ext2") || !strcmp(fstype, "ext3") || !strcmp(fstype, "ext4")) return FH_EXT;
	if (!strcmp(fstype, "tmpfs")) return FH_SHMEM;
	if (!strcmp(fstype, "cgroup2")) return FH_KERNFS;
	return FH_NONE;
}

/* The mount ID and handle kind of what kp names; a link not followed belongs to
 * its directory's mount, as statx says of it */
static int fh_path_mount(char *kp, int islnk, uint32_t *mnt_id)
{
	char *cut = islnk ? strrchr(kp, '/') : NULL;
	if (cut == kp) { vfs_path_mount_root("/", mnt_id); return fh_kind(vfs_path_fstype("/")); }
	if (cut) *cut = '\0';
	vfs_path_mount_root(kp, mnt_id);
	int kind = fh_kind(vfs_path_fstype(kp));
	if (cut) *cut = '/';
	return kind;
}

/* Linux's encodings, into buf; the handle's size in bytes, its type in *type.
 * 0: this filesystem makes none. */
static uint32_t fh_encode(int kind, int fid, const vfs_stat_t *ks, uint32_t *buf, int *type)
{
	uint64_t ino = ks->ino;
	switch (kind) {
	case FH_EXT:
		buf[0] = (uint32_t)ino; buf[1] = ks->generation;
		*type = FILEID_INO32_GEN;
		return 8;
	case FH_SHMEM:
		buf[0] = ks->generation; buf[1] = (uint32_t)ino; buf[2] = (uint32_t)(ino >> 32);
		*type = FILEID_INO32_GEN;
		return 12;
	case FH_KERNFS:
		memcpy(buf, &ino, 8);
		*type = FILEID_KERNFS;
		return 8;
	}
	if (!fid) return 0;
	memcpy(buf, &ino, 8);   /* a packed u64 then the generation, as Linux's struct fid i64 */
	buf[2] = ks->generation;
	*type = FILEID_INO64_GEN;
	return 12;
}

static long sys_name_to_handle_at(int dirfd, const char *upath, void *ufh, int *umnt, int flags)
{
	/* AT_HANDLE_MNT_ID_UNIQUE and AT_HANDLE_CONNECTABLE (newer Linux) are not
	 * here: EINVAL, which callers take as "not this kernel" and fall back */
	if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH | AT_HANDLE_FID)) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	process_t *p = task_current();
	vfs_stat_t ks = {0};
	uint32_t mnt_id = 0;
	int kind = FH_NONE, have = 0;

	if (flags & AT_EMPTY_PATH) {
		char tmp[2];
		if (strncpy_from_user(tmp, upath, 2) < 0) return -EFAULT;
		if (!tmp[0] && dirfd != AT_FDCWD) {
			vfs_file_t *f = (p && p->fds) ? fget_raw(p->fds, dirfd) : NULL;
			if (!f || !f->inode) { if (f) fput(f); return -EBADF; }
			vfs_inode_getattr(f->inode, &ks);
			vfs_file_mount_root(f, &mnt_id);
			kind = fh_kind(vfs_file_fstype(f));
			fput(f);
			have = 1;
		} else if (!tmp[0]) {   /* the working directory itself */
			fs_path_t *cwd = fs_cwd_get(p->fs);
			size_t n = strlen(cwd->s);
			if (n < PATH_MAX) memcpy(kp, cwd->s, n + 1);
			fs_path_put(cwd);
			if (n >= PATH_MAX) return -ENAMETOOLONG;
			if (vfs_stat(kp, &ks) != 0) return -ENOENT;
			kind = fh_path_mount(kp, 0, &mnt_id);
			have = 1;
		}
	}
	if (!have) {
		int slash;
		int r = resolve_path_slash(kp, dirfd, upath, &slash);
		if (r) return r;
		/* the last name is followed only when asked (AT_SYMLINK_FOLLOW), or
		 * when a trailing slash says it must be a directory */
		int follow = (flags & AT_SYMLINK_FOLLOW) || slash;
		if ((follow ? vfs_stat(kp, &ks) : vfs_lstat(kp, &ks)) != 0) return -ENOENT;
		if (slash && !S_ISDIR(ks.mode)) return -ENOTDIR;
		kind = fh_path_mount(kp, S_ISLNK(ks.mode), &mnt_id);
	}

	uint32_t buf[4];
	int type = FILEID_INVALID;
	uint32_t need = fh_encode(kind, !!(flags & AT_HANDLE_FID), &ks, buf, &type);
	if (!need) return -EOPNOTSUPP;

	fh_head_t h;
	if (copy_from_user(&h, ufh, sizeof(h))) return -EFAULT;
	if (h.handle_bytes > MAX_HANDLE_SZ) return -EINVAL;
	/* too small: EOVERFLOW, with the size it takes in handle_bytes, so a caller
	 * can ask with 0 first and then with that */
	long ret = 0;
	uint32_t give = need;
	if (need > h.handle_bytes) { ret = -EOVERFLOW; type = FILEID_INVALID; give = 0; }
	h.handle_bytes = need;
	h.handle_type = type;
	if (copy_to_user(umnt, &mnt_id, sizeof(mnt_id)) ||
	    copy_to_user(ufh, &h, sizeof(h)) ||
	    (give && copy_to_user((uint8_t *)ufh + sizeof(h), buf, give)))
		return -EFAULT;
	return ret;
}

/* Up from path (a file on mount mnt_id) to that mount's root, in place */
static int fh_mount_root_path(char *path, uint32_t mnt_id)
{
	for (;;) {
		uint32_t id = 0;
		if (vfs_path_mount_root(path, &id) == 1 && id == mnt_id) return 0;
		if (!strcmp(path, "/")) return -ESTALE;
		char *cut = strrchr(path, '/');
		if (!cut) return -ESTALE;
		if (cut == path) path[1] = '\0';
		else *cut = '\0';
	}
}

#define FH_SCAN_DEPTH 64   /* directories deep a handle is looked for */

/* The path of inode ino on mount mnt_id, whose root path holds: replaced by it.
 * Each directory's entries come by readdir, which tells inode numbers without
 * reading inodes; a directory another mount covers is not entered (what is
 * under it is not reachable by path, and what is on it is another filesystem). */
static int fh_find(char *path, uint32_t mnt_id, uint64_t ino)
{
	vfs_stat_t ks = {0};
	if (vfs_lstat(path, &ks) == 0 && ks.ino == ino) return 0;
	KARRAY(uint32_t, cur, FH_SCAN_DEPTH);
	KARRAY(uint32_t, len, FH_SCAN_DEPTH);
	KBUF(deb, sizeof(vfs_dirent_t));
	vfs_dirent_t *de = (vfs_dirent_t *)deb;
	if (!cur || !len || !de) return -ENOMEM;
	int depth = 0;
	cur[0] = 0;
	len[0] = strcmp(path, "/") ? (uint32_t)strlen(path) : 0;   /* "/": children are "/name" */
	for (;;) {
		if (len[depth]) path[len[depth]] = '\0';
		else { path[0] = '/'; path[1] = '\0'; }
		if (vfs_readdir(path, cur[depth], de) != 0) {
			if (!depth) return -ESTALE;
			depth--;
			continue;
		}
		cur[depth] = de->next_off;
		if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
		size_t nl = strlen(de->name);
		if (len[depth] + 1 + nl >= PATH_MAX) continue;
		path[len[depth]] = '/';
		memcpy(path + len[depth] + 1, de->name, nl + 1);
		int isdir = S_ISDIR(de->mode);
		if (isdir) {
			uint32_t id = 0;
			vfs_path_mount_root(path, &id);
			if (id != mnt_id) continue;
		}
		if (de->ino == ino) return 0;
		if (isdir && depth + 1 < FH_SCAN_DEPTH) {
			depth++;
			len[depth] = len[depth - 1] + 1 + (uint32_t)nl;
			cur[depth] = 0;
		}
	}
}

static long sys_open_by_handle_at(int mount_fd, const void *ufh, int flags)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	process_t *p = task_current();
	uint32_t mnt_id = 0;
	int kind;

	/* the mount the handle is decoded on: mount_fd's, or the working directory's */
	if (mount_fd == AT_FDCWD) {
		fs_path_t *cwd = fs_cwd_get(p->fs);
		size_t n = strlen(cwd->s);
		if (n < PATH_MAX) memcpy(kp, cwd->s, n + 1);
		fs_path_put(cwd);
		if (n >= PATH_MAX) return -ENAMETOOLONG;
		vfs_path_mount_root(kp, &mnt_id);
		kind = fh_kind(vfs_path_fstype(kp));
	} else {
		vfs_file_t *f = (p && p->fds) ? fget_raw(p->fds, mount_fd) : NULL;
		if (!f) return -EBADF;
		const char *fp = f->lpath ? f->lpath : f->path;
		size_t n = strlen(fp);
		int named = fp[0] == '/' && n < PATH_MAX && f->mnt;
		if (named) memcpy(kp, fp, n + 1);
		vfs_file_mount_root(f, &mnt_id);
		kind = fh_kind(vfs_file_fstype(f));
		fput(f);
		if (!named) return -ESTALE;   /* no mount (a pipe, a socket): nothing to decode on */
	}
	/* Linux may_decode_fh: opening by handle passes every directory's search
	 * permission, so it is CAP_DAC_READ_SEARCH's */
	if (!capable_task(p, CAP_DAC_READ_SEARCH)) return -EPERM;

	fh_head_t h;
	if (copy_from_user(&h, ufh, sizeof(h))) return -EFAULT;
	if (!h.handle_bytes || h.handle_bytes > MAX_HANDLE_SZ || h.handle_type < 0) return -EINVAL;
	uint32_t buf[MAX_HANDLE_SZ / 4] = {0};
	if (copy_from_user(buf, (const uint8_t *)ufh + sizeof(h), h.handle_bytes)) return -EFAULT;

	uint64_t ino = 0;
	uint32_t gen = 0;
	int has_gen = 1;
	switch (kind) {
	case FH_EXT:
		if ((h.handle_type != FILEID_INO32_GEN && h.handle_type != FILEID_INO32_GEN_PARENT) ||
		    h.handle_bytes < 8)
			return -ESTALE;
		ino = buf[0]; gen = buf[1];
		if (ino != 2 && ino < 11) return -ESTALE;   /* reserved inodes, as ext4_nfs_get_inode */
		break;
	case FH_SHMEM:
		if (h.handle_bytes < 12) return -ESTALE;
		gen = buf[0]; ino = buf[1] | (uint64_t)buf[2] << 32;
		break;
	case FH_KERNFS:
		if (h.handle_type != FILEID_KERNFS || h.handle_bytes < 8) return -ESTALE;
		memcpy(&ino, buf, 8);
		has_gen = 0;
		break;
	default:
		return -ESTALE;   /* a filesystem that decodes no handles (an AT_HANDLE_FID one included) */
	}
	if (!ino) return -ESTALE;

	int r = fh_mount_root_path(kp, mnt_id);
	if (!r) r = fh_find(kp, mnt_id, ino);
	if (r) return r;
	if (has_gen) {
		vfs_stat_t ks = {0};
		if (vfs_lstat(kp, &ks) != 0 || ks.ino != ino || ks.generation != gen) return -ESTALE;
	}
	/* the file itself is opened, never what a link names: a symlink opens only
	 * with O_PATH, else ELOOP, as Linux's; nothing is made */
	flags &= ~(O_CREAT | O_EXCL);
	flags |= O_NOFOLLOW;
	return open_resolved(kp, 0, flags, 0);
}
