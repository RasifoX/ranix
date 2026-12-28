/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/socket.h>
#include <kernel/block.h>
#include <kernel/pathbuf.h>
#include <kernel/termios_abi.h>

/* ── ioctl ───────────────────────────────────────────────── */

#define TIOCGWINSZ  0x5413
#define TCGETS      0x5401
#define TIOCSPROMPT 0x54FF  /* Ranix: set TTY prompt string */
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCSPGRP  0x5410
#define TIOCGPGRP  0x540F
#define FIONCLEX   0x5450
#define FIOCLEX    0x5451
#define FIONBIO    0x5421
#define FIOASYNC   0x5452
#define FIONREAD   0x541B

static pid_t tty_fg_pgrp = 1;

typedef struct { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; } linux_winsize_t;

/* FS_IOC_FIEMAP (<linux/fiemap.h>) */
#define FS_IOC_FIEMAP    0xC020660BU
#define FIEMAP_FLAG_SYNC 0x1
#define FIEMAP_BATCH     1024   /* extents copied out per call */
typedef struct { uint64_t start, length; uint32_t flags, mapped, count, reserved; } fiemap_hdr_t;
typedef struct { uint64_t logical, physical, length, rsv64[2]; uint32_t flags, rsv[3]; } fiemap_ext_t;

/* Linux ioctl_fiemap() + fiemap_prep() (fs/ioctl.c): the filesystem's runs of a
 * file; with no room asked for (count 0) only how many there are. */
static long ioctl_fiemap(vfs_file_t *f, void *ua)
{
	fiemap_hdr_t h;
	if (copy_from_user(&h, ua, sizeof(h))) return -EFAULT;
	if (!f->inode->fops->extents) return -EOPNOTSUPP;
	if (h.length == 0) return -EINVAL;
	if (h.flags & ~FIEMAP_FLAG_SYNC) return -EBADR;
	uint32_t want = h.count < FIEMAP_BATCH ? h.count : FIEMAP_BATCH;
	vfs_extent_t *ex = want ? kmalloc(want * sizeof(*ex)) : NULL;
	if (want && !ex) return -ENOMEM;
	if (h.flags & FIEMAP_FLAG_SYNC) vfs_fsync_inode(f->inode);
	long total = f->inode->fops->extents(f, h.start, h.length, ex, want);
	long r = total < 0 ? total : 0;
	if (!r) {
		uint32_t n = (uint32_t)total < want ? (uint32_t)total : want;
		h.mapped = h.count ? n : (uint32_t)total;
		for (uint32_t i = 0; i < n && !r; i++) {
			fiemap_ext_t e;
			memset(&e, 0, sizeof(e));
			e.logical = ex[i].logical; e.physical = ex[i].physical;
			e.length = ex[i].length;   e.flags = ex[i].flags;
			if (copy_to_user((uint8_t *)ua + sizeof(h) + (size_t)i * sizeof(e), &e, sizeof(e))) r = -EFAULT;
		}
		if (!r && copy_to_user(ua, &h, sizeof(h))) r = -EFAULT;
	}
	kfree(ex);
	return r;
}

/* FIBMAP and FIGETBSZ (<linux/fs.h>: _IO(0x00, 1), _IO(0x00, 2)) */
#define FIBMAP   1u
#define FIGETBSZ 2u
#define FICLONE      0x40049409u   /* _IOW(0x94, 9, int) */
#define FICLONERANGE 0x4020940du   /* _IOW(0x94, 13, struct file_clone_range) */

/* FICLONE/FICLONERANGE, as Linux's ioctl_file_clone and do_clone_file_range up
 * to the filesystem's remap_file_range, which none here has: the source fd
 * (EBADF), one mount (EXDEV), regular files (EISDIR, EINVAL), the open modes
 * (EBADF), then EOPNOTSUPP. It was ENOTTY (LTP ioctl_ficlone02); cp --reflink=auto
 * falls back to copying on EOPNOTSUPP, which ENOTTY also gave, but tools that
 * tell "no reflink here" from "not a file" read the errno. */
static long ioctl_file_clone(vfs_file_t *dst, unsigned long cmd, unsigned long arg)
{
	int64_t sfd;
	if (cmd == FICLONE) sfd = (int64_t)(int)arg;
	else if (copy_from_user(&sfd, (void *)(uintptr_t)arg, sizeof(sfd)) != 0) return -EFAULT;
	if (sfd < 0 || sfd > 0x7fffffff) return -EBADF;
	vfs_file_t *src = fget(task_current()->fds, (int)sfd);
	if (!src) return -EBADF;
	long r = -EOPNOTSUPP;
	if (src->mnt != dst->mnt) r = -EXDEV;
	else if (!src->inode || !dst->inode) r = -EINVAL;
	else if (S_ISDIR(src->inode->mode) || S_ISDIR(dst->inode->mode)) r = -EISDIR;
	else if (!S_ISREG(src->inode->mode) || !S_ISREG(dst->inode->mode)) r = -EINVAL;
	else if ((src->flags & 3) == O_WRONLY || !(dst->flags & 3) || (dst->flags & O_APPEND)) r = -EBADF;
	fput(src);
	return r;
}

/* Linux ioctl_fibmap (fs/ioctl.c): the filesystem block behind logical block
 * *ua, 0 for a hole; CAP_SYS_RAWIO, and EINVAL where the filesystem maps no
 * blocks (bmap). Blocks are the filesystem's own (st_blksize), and bmap's
 * 512-byte sectors are on the filesystem's device. */
static long ioctl_fibmap(vfs_file_t *f, int *ua)
{
	if (!capable_task(task_current(), CAP_SYS_RAWIO)) return -EPERM;
	int blk;
	if (copy_from_user(&blk, ua, sizeof(blk))) return -EFAULT;
	if (blk < 0) return -EINVAL;
	if (!f->inode->fops || !f->inode->fops->bmap) return -EINVAL;
	vfs_stat_t vs;
	if (vfs_inode_getattr(f->inode, &vs)) return -EINVAL;
	uint64_t bs = vfs_stat_blksize(&vs);
	void *dev = NULL;
	uint64_t sec = f->inode->fops->bmap(f, (uint64_t)blk * bs, &dev);
	uint64_t phys = sec * 512 / bs;
	if (phys > 0x7fffffff) return -ERANGE;
	int out = (int)phys;
	return copy_to_user(ua, &out, sizeof(out)) ? -EFAULT : 0;
}

static long sys_ioctl(int fd, uint32_t cmd, uint64_t arg)
{
	cmd = arch_ioctl_cmd(cmd);   /* the drivers know the generic numbers */
	process_t  *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);   /* pin: ioctl fops may block (tty, block dev) */
	if (f) {
		long r;
		switch (cmd) {
		case FIONBIO: {   /* any file: libuv sets stdout nonblocking this way */
			int on;
			r = copy_from_user(&on, (void *)(uintptr_t)arg, sizeof(on)) ? -14 : 0;
			if (r == 0) {
				if (on) f->flags |=  O_NONBLOCK;
				else    f->flags &= ~O_NONBLOCK;
			}
			break;
		}
		case FIOASYNC: {   /* nginx sets it on the socket to each worker, or starts none */
			int on;
			r = copy_from_user(&on, (void *)(uintptr_t)arg, sizeof(on)) ? -EFAULT : vfs_file_set_async(f, on != 0);
			break;
		}
		case FIOCLEX:
		case FIONCLEX:
			fd_set_cloexec(p->fds, fd, cmd == FIOCLEX);
			r = 0;
			break;
		case FIONREAD:   /* a regular file: what is left past the offset (Linux do_vfs_ioctl) */
			if (f->inode && S_ISREG(f->inode->mode)) {
				uint64_t size = f->inode->size;
				if (f->inode->iops && f->inode->iops->stat) {   /* the size fstat shows */
					vfs_stat_t vs = {0};
					if (f->inode->iops->stat(f->inode, &vs) == 0) size = vs.size;
				}
				int n = (int)((off_t)size - f->pos);
				r = copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
				break;
			}
			/* fall through */
		default:
			if (cmd == FS_IOC_FIEMAP && f->inode) {   /* no fiemap here: EOPNOTSUPP, as Linux */
				r = f->inode->fops && f->inode->fops->extents ? ioctl_fiemap(f, (void *)(uintptr_t)arg) : -EOPNOTSUPP;
				break;
			}
			if (cmd == FICLONE || cmd == FICLONERANGE) {
				r = ioctl_file_clone(f, cmd, arg);
				break;
			}
			if (cmd == FIBMAP && f->inode && S_ISREG(f->inode->mode)) {
				r = ioctl_fibmap(f, (int *)(uintptr_t)arg);
				break;
			}
			if (cmd == FIGETBSZ && f->inode && (S_ISREG(f->inode->mode) || S_ISDIR(f->inode->mode))) {
				vfs_stat_t vs;   /* the filesystem's block size, as Linux's i_sb->s_blocksize */
				int bs = vfs_inode_getattr(f->inode, &vs) ? 4096 : (int)vfs_stat_blksize(&vs);
				r = copy_to_user((void *)(uintptr_t)arg, &bs, sizeof(bs)) ? -EFAULT : 0;
				break;
			}
			r = vfs_fileattr_ioctl(f, cmd, arg);   /* chattr, where the filesystem keeps flags */
			if (r != -ENOTTY) break;
			r = (f->inode && f->inode->fops && f->inode->fops->ioctl)
			  ? f->inode->fops->ioctl(f, cmd, arg)
			  : -25; /* fd exists but has no ioctl (pipe, regular file…) */
		}
		fput(f);
		return r;
	}
	/* fd not in table — fallback for stdin/stdout before /dev/console open */
	if (fd < 0 || fd > 2) return -EBADF;
	switch (cmd) {
	case TIOCGWINSZ: {
		linux_winsize_t ws = {24, 80, 0, 0};
		return copy_to_user((void *)(uintptr_t)arg, &ws, sizeof(ws)) ? -14 : 0;
	}
	case TCGETS: {
		uint8_t termios[TERMIOS_K_SIZE]; memset(termios, 0, sizeof termios);
		return termios_to_user((void *)(uintptr_t)arg, termios, 0);
	}
	case TCSETS: case TCSETSW: case TCSETSF: return 0;
	case TIOCGPGRP: { int pgid = (int)tty_fg_pgrp; return copy_to_user((void *)(uintptr_t)arg, &pgid, 4) ? -14 : 0; }
	case TIOCSPGRP: { int pgid; if (copy_from_user(&pgid, (void *)(uintptr_t)arg, 4) != 0) return -EFAULT; tty_fg_pgrp = pgid; return 0; }
	case TIOCSPROMPT: {
		return 0;
	}
	default: return -ENOTTY;
	}
}

/* ── symlink / readlink ───────────────────────────────────── */

static long sys_symlinkat(const char *t, int d, const char *lp)
{
	char *kt = kmalloc(PATH_MAX);
	if (!kt) return -ENOMEM;
	char *klp = kmalloc(PATH_MAX);
	if (!klp) { kfree(kt); return -ENOMEM; }
	long ret;
	int r;
	if ((r = copy_path_from_user(kt, t)) || (r = resolve_new_path(klp, d, lp, 0)))
		ret = r;
	else
		ret = vfs_symlink(kt, klp);
	kfree(kt); kfree(klp);
	return ret;
}
static long sys_symlink(const char *t, const char *lp) { return sys_symlinkat(t, AT_FDCWD, lp); }

static long sys_linkat(int od, const char *o, int nd, const char *n, int f)
{
	if (f & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	char *ko = kmalloc(PATH_MAX);
	if (!ko) return -ENOMEM;
	char *kn = kmalloc(PATH_MAX);
	if (!kn) { kfree(ko); return -ENOMEM; }
	long ret;
	int r;
	char first = 0;
	if ((f & AT_EMPTY_PATH) && copy_from_user(&first, o, 1) == 0 && first == 0) {
		/* the fd itself (Linux: CAP_DAC_READ_SEARCH); for an O_TMPFILE file
		 * that is how it gets a name, having none to resolve */
		vfs_file_t *fl = fget_raw(task_current()->fds, od);
		if (fl && fl->inode && fl->inode->linkable) {
			ret = !capable_task(task_current(), CAP_DAC_READ_SEARCH) ? -ENOENT
			    : (r = resolve_new_path(kn, nd, n, 0)) ? r : vfs_link_file(fl, kn);
			fput(fl);
			kfree(ko); kfree(kn);
			return ret;
		}
		if (fl) fput(fl);
	}
	if ((r = resolve_path(ko, od, o)) || (r = resolve_new_path(kn, nd, n, 0)))
		ret = r;
	else {
		ret = vfs_link(ko, kn, (f & AT_SYMLINK_FOLLOW) != 0);
	}
	kfree(ko); kfree(kn);
	return ret;
}

/* ── chmod / chown ───────────────────────────────────────── */

static long sys_chmod(const char *p, mode_t m)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, AT_FDCWD, p);
	if (r) return r;
	return vfs_chmod(kp, m);
}
static long sys_fchmod(int fd, mode_t m)
{
	FDGET(ref, fd);
	vfs_file_t *f = ref.file;
	if (!f || !f->inode) return -EBADF;
	if (f->mnt_flags & MS_RDONLY) return -EROFS;
	return vfs_chmod_inode(f->inode, m);
}
/* fchmodat takes three arguments in the Linux ABI: it has no flags, so whatever
 * a libc left in the fourth register means nothing. fchmodat2 has the flags. */
static long sys_fchmodat(int d, const char *p, mode_t m)
{
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, d, p);
	if (r) return r;
	return vfs_chmod(kp, m);
}
/* chown's ids as the caller's user namespace names them, held as kuids */
static int chown_ids_in(uid_t *u, gid_t *g)
{
	return uid_from_user(u) || gid_from_user(g) ? -EINVAL : 0;
}

static long sys_chown(const char *p, uid_t u, gid_t g)
{
	if (chown_ids_in(&u, &g)) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, AT_FDCWD, p);
	if (r) return r;
	return vfs_chown(kp, u, g);
}
static long sys_fchown(int fd, uid_t u, gid_t g)
{
	FDGET(ref, fd);
	vfs_file_t *f = ref.file;
	if (!f || !f->inode) return -EBADF;
	if (chown_ids_in(&u, &g)) return -EINVAL;
	if (f->mnt_flags & MS_RDONLY) return -EROFS;
	return vfs_chown_inode(f->inode, u, g);
}
/* fchownat / fchmodat2 with AT_EMPTY_PATH and "": the file d names itself, an
 * O_PATH descriptor too (Linux: only fchown/fchmod refuse one), the cwd for
 * AT_FDCWD. LTP fchmodat2_01 chmods a directory through O_PATH: EBADF here.
 * Returns 1 and sets *r when the call is of that form. */
static int empty_path_attr(int d, const char *p, int flags, int chmod, mode_t m, uid_t u, gid_t g, long *r)
{
	char t[2];
	if (!(flags & AT_EMPTY_PATH) || strncpy_from_user(t, p, 2) < 0 || t[0] != '\0') return 0;
	process_t *proc = task_current();
	if (d == AT_FDCWD) {
		PATHBUF(cwd);
		*r = cwd ? resolve_cwd(cwd) : -ENOMEM;
		if (!*r) *r = chmod ? vfs_chmod(cwd, m) : vfs_chown(cwd, u, g);
		return 1;
	}
	vfs_file_t *f = (proc && proc->fds) ? fget_raw(proc->fds, d) : NULL;
	if (!f || !f->inode) { if (f) fput(f); *r = -EBADF; return 1; }
	if (f->mnt_flags & MS_RDONLY) *r = -EROFS;
	else *r = chmod ? vfs_chmod_inode(f->inode, m) : vfs_chown_inode(f->inode, u, g);
	fput(f);
	return 1;
}

static long sys_fchownat(int d, const char *p, uid_t u, gid_t g, int flags)
{
	long er;
	/* Linux do_fchownat: unknown flag bits are EINVAL before anything else */
	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	if (chown_ids_in(&u, &g)) return -EINVAL;
	if (empty_path_attr(d, p, flags, 0, 0, u, g, &er)) return er;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, d, p);
	if (r) return r;
	return (flags & AT_SYMLINK_NOFOLLOW) ? vfs_lchown(kp, u, g) : vfs_chown(kp, u, g);
}

/* ── read / write / open / stat ──────────────────────────────────────────────
 * Thin wrappers over the VFS: validate the user pointer, then call vfs_*.
 * writev/readv loop over iovecs on one file; sendfile copies in-kernel between
 * two. resolve_path (sys/syscall_fs.c) turns a
 * dirfd + user path into a kernel path for the path-based opens.
 * ───────────────────────────────────────────────────────────────────────── */

/* A transfer whose buffer is no user memory: a descriptor that is not open, or
 * not for this direction, is what the caller hears of first. */
static long bad_buffer(int fd, int writing)
{
	FDGET(f, fd);
	if (!f.file) return -EBADF;
	int acc = f.file->flags & 3;
	return acc == (writing ? O_RDONLY : O_WRONLY) ? -EBADF : -EFAULT;
}

static long sys_write(int fd, const void *buf, size_t len)
{
	return task_io_called(access_ok(buf, len) ? vfs_write(fd, buf, len) : bad_buffer(fd, 1), 1);
}

static long sys_read(int fd, void *buf, size_t len)
{
	return task_io_called(access_ok(buf, len) ? vfs_read(fd, buf, len) : bad_buffer(fd, 0), 0);
}

/* writev to a pipe of at most what the pipe takes atomically (PIPE_BUF_SIZE - 1,
 * pipe_write's rule) is one write, as on Linux: gathered here and written once.
 * Written iovec by iovec, a reader could take the first part and close the pipe
 * before the rest came, and the writer died of SIGPIPE although its whole record
 * was sent (musl's printf ends a line with a two-iovec writev). 1: handled. */
static int writev_pipe_atomic(vfs_file_t *f, const iovec_t *iov, int cnt, long *ret)
{
	if (!f->inode || !S_ISFIFO(f->inode->mode) || cnt < 2 || cnt > 8) return 0;   /* stdio uses 2 */

	iovec_t v[8];
	size_t total = 0;
	for (int i = 0; i < cnt; i++) {
		if (copy_from_user(&v[i], &iov[i], sizeof(v[i])) != 0) { *ret = -EFAULT; return 1; }
		if (v[i].iov_len > PIPE_BUF_SIZE - 1 - total) return 0;   /* too big: not atomic */
		total += v[i].iov_len;
	}
	if (total == 0) { *ret = 0; return 1; }
	uint8_t *kbuf = kmalloc(total);
	if (!kbuf) { *ret = -ENOMEM; return 1; }
	size_t off = 0;
	for (int i = 0; i < cnt; i++) {
		if (v[i].iov_len && copy_from_user(kbuf + off, v[i].iov_base, v[i].iov_len) != 0) {
			kfree(kbuf);
			*ret = -EFAULT;
			return 1;
		}
		off += v[i].iov_len;
	}
	*ret = vfs_file_kwrite(f, kbuf, total);
	kfree(kbuf);
	return 1;
}

/* The whole request before any of it moves, as Linux's import_iovec: at most
 * IOV_MAX vectors, and none whose length is negative as the ABI's ssize_t
 * (EINVAL; a sum past it is cut short, not refused). size_t is 32 bits on
 * mips, where (size_t)-1 checked as a 64-bit number passed and the copy failed
 * with EFAULT; readv and writev did not check at all. Then every piece has to
 * lie in user space (EFAULT). The descriptor comes before all of it (EBADF).
 * The bytes asked for, at most Linux's MAX_RW_COUNT, or -errno. */
static long iov_check(const vfs_file_t *f, const iovec_t *iov, int cnt)
{
	if (!f) return -EBADF;
	if (cnt < 0 || cnt > 1024) return -EINVAL;   /* IOV_MAX */
	long total = 0;
	int outside = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return -EFAULT;
		if (v.iov_len > ((size_t)-1 >> 1)) return -EINVAL;
		if (v.iov_len > (size_t)(0x7ffff000L - total)) v.iov_len = (size_t)(0x7ffff000L - total);
		if (v.iov_len && !access_ok(v.iov_base, v.iov_len)) outside = 1;
		total += (long)v.iov_len;
	}
	return outside ? -EFAULT : total;
}

/* A file whose writes are records (fops->write_record): the pieces gathered
 * and written once, as Linux passes the whole iov_iter to write_iter. Written
 * piece by piece, each piece of systemd's "<30>systemd[1]: text" line became
 * its own kmsg record, and four console lines. Returns 1 when it handled the
 * call (*ret set). */
static int writev_record(vfs_file_t *f, const iovec_t *iov, int cnt, long *ret)
{
	if (!f->inode || !f->inode->fops || !f->inode->fops->write_record || cnt < 2) return 0;
	size_t total = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) { *ret = -EFAULT; return 1; }
		if (v.iov_len > (size_t)f->inode->fops->write_record - total) { *ret = -EINVAL; return 1; }
		total += v.iov_len;
	}
	if (total == 0) { *ret = 0; return 1; }
	uint8_t *kbuf = kmalloc(total);
	if (!kbuf) { *ret = -ENOMEM; return 1; }
	size_t off = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0 ||
		    (v.iov_len && (v.iov_len > total - off || copy_from_user(kbuf + off, v.iov_base, v.iov_len) != 0))) {
			kfree(kbuf);
			*ret = -EFAULT;
			return 1;
		}
		off += v.iov_len;
	}
	*ret = vfs_file_kwrite(f, kbuf, off);
	kfree(kbuf);
	return 1;
}

static long writev_pieces(vfs_file_t *f, const iovec_t *iov, int cnt)
{
	long want = iov_check(f, iov, cnt);
	if (want <= 0) return want;

	long total = 0;
	VFS_TURN(turn);   /* the pieces are one write */
	if (vfs_write_turn(f, f->pos, (size_t)want, &turn)) return -EINTR;
	if (writev_pipe_atomic(f, iov, cnt, &total)) return total;
	if (writev_record(f, iov, cnt, &total)) return total;
	if (vfs_file_is_socket(f)) {   /* one message, not one per piece */
		total = sock_writev(f, iov, cnt);
		task_io_moved(total, 1);
		return total;
	}
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return total ? total : -EFAULT;
		if (v.iov_len == 0) continue;
		long r = access_ok(v.iov_base, v.iov_len) ? vfs_file_write(f, v.iov_base, v.iov_len, NULL) : -EFAULT;
		if (r < 0) return total ? total : r;
		total += r;
		if ((size_t)r < v.iov_len) break;   /* later iovecs must not overtake the gap */
	}
	return total;
}

static long sys_writev(int fd, const iovec_t *iov, int cnt)
{
	FDGET_POS(f, fd);
	return task_io_called(writev_pieces(f.file, iov, cnt), 1);
}

/* the offset is 64 bits wide whatever a long is (sendfile64 on a 32-bit ABI) */
static long sys_sendfile(int out_fd, int in_fd, int64_t *offset, size_t count)
{
	size_t sent = 0;
	long err = 0;
	FDGET(rin, in_fd);
	FDGET(rout, out_fd);
	vfs_file_t *in = rin.file, *out = rout.file;
	if (!in || !out) return -EBADF;
	/* bytes read from these cannot be put back if the write side then fails */
	mode_t m = in->inode->mode;
	int stream = !S_ISREG(m) && !S_ISBLK(m) && !S_ISCHR(m);
	int in_wronly = (in->flags & 3) == O_WRONLY;
	mode_t om = out->inode->mode;   /* access mode as vfs_write checks it */
	int out_rdonly = (S_ISREG(om) || S_ISBLK(om) || S_ISCHR(om) || S_ISFIFO(om)) &&
	                 (out->flags & 3) == O_RDONLY;
	if (out_rdonly || in_wronly) return -EBADF;
	/* nor into a file opened O_APPEND: sendfile writes at a position, as splice */
	if (stream || ((out->flags & O_APPEND) && !S_ISFIFO(om))) return -EINVAL;
	/* a call sends one message: 20000 bytes for a UDP socket went as five */
	int message = vfs_file_takes_messages(out);
	size_t unit = !message ? 4096 : count && count < SPLICE_MSG_MAX ? count : SPLICE_MSG_MAX;
	KBUF(buf, unit);
	if (!buf) return -ENOMEM;
	/* With an offset the read starts there and in's own position stays */
	int64_t pos = 0, start = 0;
	if (offset) {
		if (copy_from_user(&start, offset, sizeof(start)) != 0) return -EFAULT;
		if (start < 0) return -EINVAL;
		pos = vfs_file_seek(in, 0, 1);
		vfs_file_seek(in, start, 0);
	}
	/* /dev/zero to /dev/null never runs dry: stop at Linux's MAX_RW_COUNT and on
	 * a signal, or this loop cannot be killed */
	if (count > 0x7ffff000UL) count = 0x7ffff000UL;
	while (sent < count) {
		if (task_has_actionable_signal()) { err = -4; break; }
		cond_resched();   /* the kernel is not preemptible: a long copy shares the CPU */
		size_t n = count - sent;
		if (n > unit) n = unit;
		long r = vfs_file_kread(in, buf, n);
		if (r <= 0) { err = r; break; }
		long w = vfs_file_kwrite(out, buf, (size_t)r);
		if (w < r) {
			if (w < 0) err = w;
			else sent += (size_t)w;
			vfs_file_seek(in, (w < 0 ? 0 : w) - r, 1);
			break;
		}
		sent += (size_t)w;
		if (message) break;
	}
	if (offset) {
		int64_t off = start + (int64_t)sent;
		vfs_file_seek(in, pos, 0);
		if (copy_to_user(offset, &off, sizeof(off)) != 0 && !sent) return -EFAULT;
	}
	return task_io_called(task_io_called(sent ? (long)sent : err, 0), 1);
}

static long readv_pieces(vfs_file_t *f, const iovec_t *iov, int cnt)
{
	long want = iov_check(f, iov, cnt);
	if (want <= 0) return want;

	long total = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return total ? total : -EFAULT;
		if (v.iov_len == 0) continue;
		long r = access_ok(v.iov_base, v.iov_len) ? vfs_file_read(f, v.iov_base, v.iov_len) : -EFAULT;
		if (r < 0) return total ? total : r;
		total += r;
		if ((size_t)r < v.iov_len) break;   /* a further read could block with data in hand */
	}
	return total;
}

static long sys_readv(int fd, const iovec_t *iov, int cnt)
{
	FDGET_POS(f, fd);
	return task_io_called(readv_pieces(f.file, iov, cnt), 0);
}

static long open_resolved(char *kpath, int slash, int flags, mode_t mode);

/* open(2) and openat(2) share open_resolved; each keeps its own one path
 * buffer (open is dispatched from a frame that already holds a PATH_MAX one:
 * calling sys_openat from here stacked two and overflowed the kernel stack) */
static long sys_open(const char *path, int flags, mode_t mode)
{
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int slash;
	int r = resolve_path_slash(kpath, AT_FDCWD, path, &slash);
	if (r) return r;
	return open_resolved(kpath, slash, flags, mode);
}

static long sys_openat(int dirfd, const char *path, int flags, mode_t mode)
{
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int slash;
	int r = resolve_path_slash(kpath, dirfd, path, &slash);
	if (r) return r;
	return open_resolved(kpath, slash, flags, mode);
}

/* kpath: path resolved by the caller; slash: the user's path ended in '/' */
static long open_resolved(char *kpath, int slash, int flags, mode_t mode)
{
	if (slash) {
		/* "name/" is a directory. O_CREAT makes files: EISDIR whatever is there, a
		 * file too, once the directory it would go in is found */
		if (flags & O_CREAT) {
			vfs_stat_t vs = {0};
			int r = parent_stat(kpath, &vs);
			return r ? r : -EISDIR;
		}
		flags &= ~O_NOFOLLOW;   /* "link/" is what the link names */
		flags |= O_DIRECTORY;
	}
	return vfs_open(kpath, flags, mode);
}

static long sys_close(int fd)
{
	return vfs_close(fd) == 0 ? 0 : -9;
}

/* close_range(first, last, flags): close every open fd in [first,last].
 * CLOSE_RANGE_CLOEXEC(4) marks them close-on-exec instead; CLOSE_RANGE_UNSHARE(2)
 * is accepted but the table is not unshared (single-table semantics). */
static long sys_close_range(unsigned int first, unsigned int last, unsigned int flags)
{
	if (first > last || (flags & ~6u)) return -EINVAL;
	process_t *p = task_current();
	if (!p->fds) return 0;
	if (flags & 2u) {   /* CLOSE_RANGE_UNSHARE: the table becomes this task's own first */
		int e = fd_table_unshare(&p->fds);
		if (e) return e;
	}
	unsigned int cap = (unsigned int)fd_table_cap(p->fds);
	unsigned int hi  = (last >= cap) ? (cap ? cap - 1 : 0) : last;
	for (unsigned int fd = first; fd < cap && fd <= hi; fd++) {
		if (flags & 4u) {                       /* CLOSE_RANGE_CLOEXEC */
			if (fd_is_open(p->fds, (int)fd)) fd_set_cloexec(p->fds, (int)fd, 1);
		} else {
			vfs_close((int)fd);                 /* already-closed fds return -1, ignored */
		}
	}
	return 0;
}

/* the new position, or an error: 64 bits on every CPU, which a long is not */
static off_t sys_lseek(int fd, off_t off, int whence)
{
	return vfs_seek(fd, off, whence);
}

/* the attributes of an open file; of the current directory for AT_FDCWD */
static long fd_getattr(int fd, vfs_stat_t *vs)
{
	process_t *p = task_current();
	if (fd == AT_FDCWD) {
		PATHBUF(cwd);
		int r = cwd ? resolve_cwd(cwd) : -ENOMEM;
		return r ? r : vfs_stat(cwd, vs) ? -ENOENT : 0;
	}
	vfs_file_t *f = fget_raw(p->fds, fd);
	if (!f) return -EBADF;
	vfs_inode_getattr(f->inode, vs);   /* as stat: procfs needs its mode through fstat too */
	vs->sdev = f->sdev;
	fput(f);
	return 0;
}

static long sys_fstat(int fd, linux_stat_t *st)
{
	vfs_stat_t vs;
	long r = fd < 0 ? -EBADF : fd_getattr(fd, &vs);
	return r ? r : stat_out(st, &vs);
}

