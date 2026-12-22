/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── old32: the first forms of the signal calls and of stat ──────────────────
 * 32-bit ARM and i386 have them under the same numbers and with the same
 * structs: a signal mask of one word, a struct stat with fields of 32 and 16
 * bits. The rt_ calls and stat64 replaced them; programs built before that, and
 * small C libraries, still make them. (getdents, which x86_64 has too, is in
 * syscall_fs.c.) As syscall_time32.c, compiled for every arch, called by those
 * that list them (asm/syscall_legacy.h). */

#define OLD32_UNUSED __attribute__((unused))

struct old_sigaction32 { uint32_t handler, mask, flags, restorer; };

static OLD32_UNUSED long sys_sigaction_old32(int sig, const void *act, void *oldact)
{
	struct old_sigaction32 u;
	sigaction_t new = { 0 }, old;
	if (act) {
		if (copy_from_user(&u, act, sizeof u)) return -EFAULT;
		new.sa_handler  = (void (*)(int))(uintptr_t)u.handler;
		new.sa_mask     = u.mask;
		new.sa_flags    = u.flags;
		new.sa_restorer = (void (*)(void))(uintptr_t)u.restorer;
	}
	long r = do_sigaction(sig, act ? &new : NULL, oldact ? &old : NULL);
	if (r || !oldact) return r;
	u.handler  = (uint32_t)(uintptr_t)old.sa_handler;
	u.mask     = (uint32_t)old.sa_mask;
	u.flags    = (uint32_t)old.sa_flags;
	u.restorer = (uint32_t)(uintptr_t)old.sa_restorer;
	return copy_to_user(oldact, &u, sizeof u) ? -EFAULT : 0;
}

/* the first 32 signals; the others stay as they are */
static OLD32_UNUSED long sys_sigprocmask_old32(int how, const uint32_t *set, uint32_t *oldset)
{
	process_t *p = task_current();
	uint32_t was = (uint32_t)p->sig_mask, m;
	if (set) {
		if (copy_from_user(&m, set, sizeof m)) return -EFAULT;
		uint64_t to = p->sig_mask;
		if (how == SIG_BLOCK_ABI)        to |= m;
		else if (how == SIG_UNBLOCK_ABI) to &= ~(uint64_t)m;
		else if (how == SIG_SETMASK_ABI) to = (to & ~0xffffffffULL) | m;
		else return -EINVAL;
		p->sig_mask = to & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	}
	return oldset && copy_to_user(oldset, &was, sizeof was) ? -EFAULT : 0;
}

static OLD32_UNUSED long sys_sigpending_old32(uint32_t *set)
{
	uint32_t m = (uint32_t)task_current()->sig_pending;
	return copy_to_user(set, &m, sizeof m) ? -EFAULT : 0;
}

/* sigsuspend(unused, unused, mask) */
static OLD32_UNUSED long sys_sigsuspend_old32(uint32_t mask) { return sigsuspend_with(mask); }

struct old_stat32 {
	uint32_t st_dev, st_ino;
	uint16_t st_mode, st_nlink, st_uid, st_gid;
	uint32_t st_rdev, st_size, st_blksize, st_blocks;
	uint32_t st_atime_sec, st_atime_nsec, st_mtime_sec, st_mtime_nsec, st_ctime_sec, st_ctime_nsec;
	uint32_t _unused[2];
};
_Static_assert(sizeof(struct old_stat32) == 64, "struct stat of 32-bit ARM and i386");

/* A size past 2 GB, an inode number or a count of links that does not fit is
 * EOVERFLOW, as on Linux; an id that does not is nobody's. */
static long old_stat32_out(void *st, const vfs_stat_t *vs)
{
	linux_stat_t k;
	fill_linux_stat(&k, vs);
	struct old_stat32 o = {
		.st_dev = (uint32_t)k.st_dev, .st_ino = (uint32_t)k.st_ino,
		.st_mode = (uint16_t)k.st_mode, .st_nlink = (uint16_t)k.st_nlink,
		.st_uid = ID16_OUT(k.st_uid), .st_gid = ID16_OUT(k.st_gid),
		.st_rdev = (uint32_t)k.st_rdev, .st_size = (uint32_t)k.st_size,
		.st_blksize = (uint32_t)k.st_blksize, .st_blocks = (uint32_t)k.st_blocks,
		.st_atime_sec = (uint32_t)k.st_atime_sec, .st_atime_nsec = (uint32_t)k.st_atime_nsec,
		.st_mtime_sec = (uint32_t)k.st_mtime_sec, .st_mtime_nsec = (uint32_t)k.st_mtime_nsec,
		.st_ctime_sec = (uint32_t)k.st_ctime_sec, .st_ctime_nsec = (uint32_t)k.st_ctime_nsec,
	};
	if (k.st_size > 0x7fffffff || o.st_ino != k.st_ino || o.st_nlink != k.st_nlink) return -EOVERFLOW;
	return copy_to_user(st, &o, sizeof o) ? -EFAULT : 0;
}

static OLD32_UNUSED long sys_stat_old32(const char *path, void *st, int nofollow)
{
	vfs_stat_t vs;
	long r = path_getattr(AT_FDCWD, path, nofollow, &vs);
	return r ? r : old_stat32_out(st, &vs);
}

static OLD32_UNUSED long sys_fstat_old32(int fd, void *st)
{
	vfs_stat_t vs;
	long r = fd < 0 ? -EBADF : fd_getattr(fd, &vs);
	return r ? r : old_stat32_out(st, &vs);
}
