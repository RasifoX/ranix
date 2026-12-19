/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── disk quotas: quotactl, quotactl_fd ─────────────────────
 *
 * Linux keeps per-user, per-group and per-project limits on a filesystem
 * whose driver has quota operations. quotactl names the filesystem by its
 * block device, quotactl_fd by any file on it; cmd is QCMD(subcommand, type):
 * the subcommand above 8 bits, the type (USRQUOTA 0, GRPQUOTA 1, PRJQUOTA 2)
 * below. Ranix keeps no quota files, so it answers as Linux does where quota
 * accounting is off: a filesystem with no quota operations (all but the ext
 * family) is ENOSYS for every subcommand; on ext2/3/4 the queries and changes
 * find no quota (ESRCH), sync and quota off succeed with nothing to do, and
 * quota on finds no quota format (ext2) or a filesystem not mounted with
 * quota options (ext3/4, EINVAL). Permissions, argument checks and their
 * order follow Linux's fs/quota/quota.c. */

#define Q_SYNC_          0x800001
#define Q_QUOTAON_       0x800002
#define Q_QUOTAOFF_      0x800003
#define Q_GETFMT_        0x800004
#define Q_GETINFO_       0x800005
#define Q_SETINFO_       0x800006
#define Q_GETQUOTA_      0x800007
#define Q_SETQUOTA_      0x800008
#define Q_GETNEXTQUOTA_  0x800009
#define Q_XQUOTAON_      0x5801   /* ('X' << 8) + n: the XFS-style subcommands */
#define Q_XQUOTAOFF_     0x5802
#define Q_XGETQUOTA_     0x5803
#define Q_XSETQLIM_      0x5804
#define Q_XGETQSTAT_     0x5805
#define Q_XQUOTARM_      0x5806
#define Q_XQUOTASYNC_    0x5807
#define Q_XGETQSTATV_    0x5808
#define Q_XGETNEXTQUOTA_ 0x5809
#define MAXQUOTAS_       3

/* The quota types a filesystem's driver handles on Linux (s_quota_types):
 * ext2 user and group, ext3 and ext4 also project; 0: no quota operations. */
static unsigned quota_types_of(const char *fs)
{
	if (!fs) return 0;
	if (!strcmp(fs, "ext2")) return 3;
	if (!strcmp(fs, "ext3") || !strcmp(fs, "ext4")) return 7;
	return 0;
}

/* Linux's quotactl_cmd_write: the subcommands that need the mount writable */
static int quota_cmd_writes(unsigned cmds)
{
	switch (cmds) {
	case Q_GETFMT_: case Q_GETINFO_: case Q_SYNC_: case Q_XGETQSTAT_:
	case Q_XGETQSTATV_: case Q_XGETQUOTA_: case Q_XGETNEXTQUOTA_: case Q_XQUOTASYNC_:
		return 0;
	}
	return 1;
}

/* Linux's check_quotactl_permission: some queries are open to all, a quota
 * of one's own uid or group may be read, the rest need CAP_SYS_ADMIN. */
static long quota_permitted(unsigned cmds, int type, uint32_t id)
{
	process_t *p = task_current();
	switch (cmds) {
	case Q_GETFMT_: case Q_SYNC_: case Q_GETINFO_: case Q_XGETQSTAT_:
	case Q_XGETQSTATV_: case Q_XQUOTASYNC_:
		return 0;
	case Q_GETQUOTA_: case Q_XGETQUOTA_:
		if ((type == 0 && p->euid == (uid_t)id) || (type == 1 && task_in_group(p, (gid_t)id)))
			return 0;
		break;
	}
	return capable_task(p, CAP_SYS_ADMIN) ? 0 : -EPERM;
}

/* Can n bytes at addr be read? EFAULT where Linux's copy_from_user fails. */
static long quota_arg_readable(const void *addr, size_t n, void *kbuf)
{
	return copy_from_user(kbuf, addr, n) ? -EFAULT : 0;
}

/* One subcommand on a filesystem of type fs. on_r and on_sdev: Q_QUOTAON's
 * quota file, looked up beforehand (an error, or the filesystem it is on);
 * sdev the filesystem's own; ro: mounted read-only. */
static long quota_cmd(const char *fs, int type, unsigned cmds, uint32_t id, void *addr,
                      long on_r, uint32_t on_sdev, uint32_t sdev, int ro)
{
	unsigned types = quota_types_of(fs);
	if (!types) return -ENOSYS;
	if (!(types & (1u << type))) return -EINVAL;
	long r = quota_permitted(cmds, type, id);
	if (r) return r;
	uint8_t buf[112];   /* the largest argument: struct fs_disk_quota */
	switch (cmds) {
	case Q_QUOTAON_:
		if (on_r) return on_r;
		if (strcmp(fs, "ext2")) return -EINVAL;   /* ext4_quota_on: no quota mount option */
		return on_sdev != sdev ? -EXDEV : -ESRCH;  /* no quota format to load */
	case Q_QUOTAOFF_:
	case Q_SYNC_:
		return 0;
	case Q_GETFMT_:
	case Q_GETINFO_:
		return -ESRCH;
	case Q_SETINFO_: {
		if ((r = quota_arg_readable(addr, 24, buf))) return r;   /* struct if_dqinfo */
		uint32_t flags, valid;
		memcpy(&flags, buf + 16, 4);
		memcpy(&valid, buf + 20, 4);
		if (valid & ~7u) return -EINVAL;               /* IIF_BGRACE | IIF_IGRACE | IIF_FLAGS */
		if ((valid & 4) && (flags & ~1u)) return -EINVAL;   /* only DQF_ROOT_SQUASH is set here */
		return -ESRCH;
	}
	case Q_SETQUOTA_:
		if ((r = quota_arg_readable(addr, 72, buf))) return r;   /* struct if_dqblk */
		return id == 0xffffffffu ? -EINVAL : -ESRCH;
	case Q_XSETQLIM_:
		if ((r = quota_arg_readable(addr, 112, buf))) return r;
		return id == 0xffffffffu ? -EINVAL : -ESRCH;
	case Q_GETQUOTA_:
	case Q_GETNEXTQUOTA_:
	case Q_XGETQUOTA_:
	case Q_XGETNEXTQUOTA_:
		return id == 0xffffffffu ? -EINVAL : -ESRCH;   /* -1 maps to no id */
	case Q_XQUOTAON_:
	case Q_XQUOTAOFF_:
	case Q_XQUOTARM_:
		if ((r = quota_arg_readable(addr, 4, buf))) return r;
		return -ENOSYS;   /* the ext drivers have no quota_enable/disable/rm_xquota */
	case Q_XGETQSTAT_:
		return -ENOSYS;   /* Linux: no quota enabled */
	case Q_XGETQSTATV_:
		if ((r = quota_arg_readable(addr, 1, buf))) return r;
		return buf[0] != 1 ? -EINVAL : -ENOSYS;   /* FS_QSTATV_VERSION1 only */
	case Q_XQUOTASYNC_:
		return ro ? -EROFS : 0;
	default:
		return -EINVAL;
	}
}

/* Q_QUOTAON's quota file, as quotactl looks it up before the device: 0 and
 * the filesystem it is on, or the lookup's error. */
static long quota_file_sdev(const char *upath, uint32_t *sdev)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	long r = resolve_path(kp, -100 /* AT_FDCWD */, upath);
	if (r) return r;
	vfs_stat_t st;
	if (vfs_stat(kp, &st) != 0) return -ENOENT;
	*sdev = st.sdev;
	return 0;
}

static long sys_quotactl(unsigned int cmd, const char *special, uint32_t id, void *addr)
{
	unsigned cmds = cmd >> 8;
	int type = (int)(cmd & 0xff);
	if (type >= MAXQUOTAS_) return -EINVAL;
	if (!special) return cmds == Q_SYNC_ ? 0 : -ENODEV;   /* Q_SYNC of every filesystem */
	long on_r = 0;
	uint32_t on_sdev = 0;
	if (cmds == Q_QUOTAON_) on_r = quota_file_sdev(addr, &on_sdev);
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	long r = resolve_path(kp, -100 /* AT_FDCWD */, special);
	if (r) return r;
	vfs_stat_t st;
	if (vfs_stat(kp, &st) != 0) return -ENOENT;
	if (!S_ISBLK(st.mode)) return -ENOTBLK;
	uint32_t sdev = sdev_decode(st.rdev);
	char fs[32];
	if ((r = vfs_sdev_fstype(sdev, fs, sizeof fs))) return r;
	return quota_cmd(fs, type, cmds, id, addr, on_r, on_sdev, sdev, 0);
}

static long sys_quotactl_fd(unsigned int fd, unsigned int cmd, uint32_t id, void *addr)
{
	vfs_file_t *f = fget_raw(task_current()->fds, (int)fd);
	if (!f) return -EBADF;
	unsigned cmds = cmd >> 8;
	int type = (int)(cmd & 0xff);
	char fs[32] = "";
	const char *mfs = vfs_file_fstype(f);
	if (mfs) { strncpy(fs, mfs, sizeof fs - 1); fs[sizeof fs - 1] = 0; }
	int ro = (f->mnt_flags & MS_RDONLY) != 0;
	uint32_t sdev = f->sdev;
	fput(f);
	if (type >= MAXQUOTAS_) return -EINVAL;
	if (ro && quota_cmd_writes(cmds)) return -EROFS;   /* mnt_want_write */
	/* no path comes with quotactl_fd: Q_QUOTAON finds an error in its place */
	return quota_cmd(fs, type, cmds, id, addr, -EINVAL, 0, sdev, ro);
}
