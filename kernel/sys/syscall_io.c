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

/* ── poll / select ───────────────────────────────────────── */

#define POLLIN  0x0001
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

typedef struct { int fd; short events; short revents; } linux_pollfd_t;

static int fd_poll_bits(int fd)
{
	process_t  *p = task_current();
	/* pinned: a sibling thread may close fd while the poll fop runs */
	vfs_file_t *f = p->fds ? fget(p->fds, fd) : NULL;
	if (!f) {
		if (fd == 0) return uart_has_data() ? 0x0001 : 0;
		return POLLNVAL;
	}
	int bits = 0x0005; /* regular file: always readable+writable */
	if (f->inode->fops && f->inode->fops->poll) {
		poll_note_key(f->inode->fops->poll_keyed ? f->inode->priv : NULL);
		bits = f->inode->fops->poll(f);
	}
	fput(f);
	return bits;
}

/* A wait's end on CLOCK_MONOTONIC: WAIT_FOREVER for none, a past instant (0)
 * for "do not wait". Ends are checked on the clock, not on the tick, so a
 * one-shot timer can end the wait when it was asked to. */
#define WAIT_FOREVER (~0ULL)
static uint64_t wait_end_after(uint64_t span_ns)
{
	uint64_t now = mono_ns();
	return span_ns >= WAIT_FOREVER - 1 - now ? WAIT_FOREVER - 1 : now + span_ns;
}
static int wait_over(uint64_t end) { return end != WAIT_FOREVER && mono_ns() >= end; }
static uint64_t wait_end_ms(int ms) { return ms < 0 ? WAIT_FOREVER : ms == 0 ? 0 : wait_end_after((uint64_t)ms * 1000000ULL); }
static uint64_t wait_end_ts(const linux_timespec_t *k)
{
	if (!k->tv_sec && !k->tv_nsec) return 0;
	if ((uint64_t)k->tv_sec >= WAIT_FOREVER / 2 / 1000000000ULL) return WAIT_FOREVER - 1;
	return wait_end_after((uint64_t)k->tv_sec * 1000000000ULL + (uint64_t)k->tv_nsec);
}

static long do_poll(linux_pollfd_t *fds, uint64_t nfds, uint64_t end);

static long sys_poll(linux_pollfd_t *fds, uint64_t nfds, int timeout_ms)
{
	return do_poll(fds, nfds, wait_end_ms(timeout_ms));
}

static long do_poll(linux_pollfd_t *fds, uint64_t nfds, uint64_t end)
{
	end = wait_end_resume(end);
	/* nfds is unbounded user input: bound it before the size multiplication */
	if (nfds > FD_MAX) return -EINVAL;
	if (nfds && !access_ok(fds, nfds * sizeof(linux_pollfd_t))) return -EFAULT;

	linux_pollfd_t *kfds = NULL;
	if (nfds) {
		kfds = kmalloc(nfds * sizeof(linux_pollfd_t));
		if (!kfds) return -ENOMEM;
		if (copy_from_user(kfds, fds, nfds * sizeof(linux_pollfd_t)) != 0) {
			kfree(kfds); return -EFAULT;
		}
	}

	int ready = 0;
	while (1) {
		poll_arm_scan();
		ready = 0;
		for (uint64_t i = 0; i < nfds; i++) {
			kfds[i].revents = 0;
			if (kfds[i].fd < 0) continue;
			int bits = fd_poll_bits(kfds[i].fd);
			if ((kfds[i].events & POLLIN)  && (bits & POLLIN))  kfds[i].revents |= POLLIN;
			if ((kfds[i].events & POLLOUT) && (bits & POLLOUT)) kfds[i].revents |= POLLOUT;
			if ((kfds[i].events & 0x2000) && (bits & 0x2000)) kfds[i].revents |= 0x2000; /* POLLRDHUP */
			if ((kfds[i].events & 0x0002) && (bits & 0x0002)) kfds[i].revents |= 0x0002; /* POLLPRI */
			/* POLLHUP/POLLERR are reported regardless of the requested events
			 * (Linux semantics): a poller waiting only for POLLIN must still
			 * wake when the peer closes, or it blocks forever. */
			if (bits & POLLHUP) kfds[i].revents |= POLLHUP;
			if (bits & POLLERR) kfds[i].revents |= POLLERR;
			if (bits & POLLNVAL) kfds[i].revents |= POLLNVAL;
			if (kfds[i].revents) ready++;
		}
		if (ready > 0 || wait_over(end)) break;
		if (task_has_actionable_signal()) { kfree(kfds); return -EINTR; }
		poll_block_ns(end);
	}

	if (nfds && copy_to_user(fds, kfds, nfds * sizeof(linux_pollfd_t)) != 0) ready = -14;
	kfree(kfds);
	return ready;
}

/* select's sets: arrays of the user's unsigned long (32 or 64 bits), fd i at
 * word i / bits, bit i % bits, as in Linux. Readable is POLLIN, POLLHUP or
 * POLLERR; writable POLLOUT or POLLERR; an exception is POLLPRI only (urgent
 * data), never a pipe (Linux POLLIN_SET / POLLOUT_SET / POLLEX_SET). All three
 * sets are written back, so a bit the caller set and that is not ready reads 0. */
#define SEL_BITS (8 * sizeof(unsigned long))
static long select_until(int nfds, void *readfds, void *writefds, void *exceptfds, uint64_t end)
{
	end = wait_end_resume(end);
	if (nfds < 0) return -EINVAL;
	fd_table_t *ft = task_current()->fds;  /* past the table nothing can be open (Linux max_fds) */
	if (ft && nfds > ft->cap) nfds = ft->cap;
	size_t words = ((size_t)nfds + SEL_BITS - 1) / SEL_BITS, bytes = words * sizeof(unsigned long);
	unsigned long *in = NULL;               /* r, w, e in, then r, w, e out */
	if (words) {
		in = kmalloc(6 * bytes);
		if (!in) return -ENOMEM;
		memset(in, 0, 6 * bytes);
	}
	unsigned long *rin = in, *win = in + words, *ein = in + 2 * words;
	unsigned long *rout = in + 3 * words, *wout = in + 4 * words, *eout = in + 5 * words;
	if ((readfds && words && copy_from_user(rin, readfds, bytes)) ||
	    (writefds && words && copy_from_user(win, writefds, bytes)) ||
	    (exceptfds && words && copy_from_user(ein, exceptfds, bytes))) {
		kfree(in);
		return -EFAULT;
	}

	long ready = 0;
	while (1) {
		poll_arm_scan();
		ready = 0;
		if (words) memset(rout, 0, 3 * bytes);
		for (int i = 0; i < nfds; i++) {
			size_t w = (size_t)i / SEL_BITS;
			unsigned long m = 1UL << (i % SEL_BITS);
			if (!((rin[w] | win[w] | ein[w]) & m)) continue;
			int bits = fd_poll_bits(i);
			if (bits & POLLNVAL) { kfree(in); return -EBADF; }
			if ((rin[w] & m) && (bits & (POLLIN | POLLHUP | POLLERR))) { rout[w] |= m; ready++; }
			if ((win[w] & m) && (bits & (POLLOUT | POLLERR)))          { wout[w] |= m; ready++; }
			if ((ein[w] & m) && (bits & 0x0002 /* POLLPRI */))         { eout[w] |= m; ready++; }
		}
		if (ready > 0 || wait_over(end)) break;
		if (task_has_actionable_signal()) { kfree(in); return -EINTR; }
		poll_block_ns(end);
	}

	if ((readfds && words && copy_to_user(readfds, rout, bytes)) ||
	    (writefds && words && copy_to_user(writefds, wout, bytes)) ||
	    (exceptfds && words && copy_to_user(exceptfds, eout, bytes)))
		ready = -EFAULT;
	kfree(in);
	return ready;
}

static long sys_select(int nfds, uint64_t *readfds, uint64_t *writefds,
                       uint64_t *exceptfds, linux_timeval_t *timeout)
{
	uint64_t end = WAIT_FOREVER;
	if (timeout) {
		linux_timeval_t tv;
		if (copy_from_user(&tv, timeout, sizeof(tv)) != 0) return -EFAULT;
		if (tv.tv_sec < 0 || tv.tv_usec < 0) return -EINVAL;
		linux_timespec_t k = { tv.tv_sec, tv.tv_usec * 1000 };
		end = wait_end_ts(&k);
	}
	return select_until(nfds, readfds, writefds, exceptfds, end);
}

/* pselect6 / ppoll */
/* The mask a pselect, ppoll or epoll_pwait waits under. make's jobserver blocks
 * SIGCHLD except in here, so a child's exit has no other way to wake it. On EINTR
 * the mask stays until signal_dispatch, as the handler has to run under it. */
static long wait_mask_enter(const void *umask)
{
	uint64_t m;
	if (sigset_from_user(&m, umask) != 0) return -EFAULT;
	process_t *p = task_current();
	p->sig_saved_mask = p->sig_mask;
	p->sig_mask = m & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	p->sig_mask_saved = 1;
	return 0;
}

static long wait_mask_leave(long ret)
{
	process_t *p = task_current();
	if (ret != -4 && p->sig_mask_saved) {
		p->sig_mask = p->sig_saved_mask;
		p->sig_mask_saved = 0;
	}
	return ret;
}

static long sys_pselect6(int nfds, uint64_t *r, uint64_t *w, uint64_t *e,
                         linux_timespec_t *ts, void *sigarg)
{
	struct { const void *set; size_t len; } sa = { NULL, 0 };
	if (sigarg && copy_from_user(&sa, sigarg, sizeof(sa)) != 0) return -EFAULT;
	uint64_t end = WAIT_FOREVER;
	if (ts) {
		linux_timespec_t k;
		if (copy_from_user(&k, ts, sizeof(k)) != 0) return -EFAULT;
		if (k.tv_sec < 0 || k.tv_nsec < 0) return -EINVAL;
		end = wait_end_ts(&k);
	}
	if (sa.set) {
		if (!sigset_size_ok(sa.len)) return -EINVAL;   /* as Linux's set_user_sigmask */
		long m = wait_mask_enter(sa.set);
		if (m) return m;
	}
	return wait_mask_leave(select_until(nfds, r, w, e, end));
}

static long sys_ppoll(linux_pollfd_t *fds, uint64_t nfds,
                      linux_timespec_t *ts, void *sigmask, size_t sigsetsize)
{
	if (sigmask && !sigset_size_ok(sigsetsize)) return -EINVAL;   /* as Linux's set_user_sigmask */
	uint64_t end = WAIT_FOREVER;
	if (ts) {   /* in nanoseconds: under a millisecond is not "no wait" */
		linux_timespec_t k;
		if (copy_from_user(&k, ts, sizeof(k)) != 0) return -EFAULT;
		if (k.tv_sec < 0 || k.tv_nsec < 0) return -EINVAL;
		end = wait_end_ts(&k);
	}
	if (sigmask) {
		long m = wait_mask_enter(sigmask);
		if (m) return m;
	}
	return wait_mask_leave(do_poll(fds, nfds, end));
}

/* ── epoll ───────────────────────────────────────────────── */

#define EPOLLIN    0x00000001
#define EPOLLOUT   0x00000004
#define EPOLLERR   0x00000008
#define EPOLLHUP   0x00000010
#define EPOLLRDHUP 0x00002000
#define EPOLLET    0x80000000
#define EPOLLONESHOT 0x40000000

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

/* struct epoll_event as the ABI has it: packed (12 bytes) only on x86_64, as
 * Linux's EPOLL_PACKED; elsewhere data aligns to 8 (16 bytes). Packed on mips
 * and aarch64, the second event's events field read the first one's data. */
#if defined(__x86_64__)
#define EPOLL_LAYOUT __attribute__((packed))
#else
#define EPOLL_LAYOUT
#endif
typedef struct {
	uint32_t events;
	uint64_t data;
} EPOLL_LAYOUT linux_epoll_event_t;
#if defined(__x86_64__)
_Static_assert(sizeof(linux_epoll_event_t) == 12, "x86_64's epoll_event is packed");
#else
_Static_assert(sizeof(linux_epoll_event_t) == 16, "epoll_event: data aligned to 8");
#endif

/* An epoll watches (file, fd) pairs, as Linux's epitems: the open file is the
 * thing watched, the number only names it. A watch holds no reference on its
 * file (it would keep a pipe end open and its reader would never see EOF); the
 * file's last fput takes it out of every epoll (epoll_file_release). Watches
 * were fd numbers re-read at each scan: a closed fd's number reused by another
 * file was silently watched in its place, and 64 watches was the limit (ENOSPC
 * on the 65th; Linux allows hundreds of thousands). The table now grows. */
#define EPOLL_WATCH_MAX 65536

typedef struct {
	vfs_file_t *file;               /* NULL: a free slot */
	int         fd;
	uint32_t    ev;
	uint8_t     disarmed;           /* EPOLLONESHOT fired: nothing, not even ERR/HUP, until MOD */
	uint64_t    data;
	uint32_t    last_ready;         /* for EPOLLET edge tracking */
	uint64_t    seen;               /* poll_gen when last reported */
	uint64_t    seen_in, seen_out;  /* the file's own edge counters when last reported */
} epitem_t;

typedef struct epoll {
	spinlock_t     lock;
	epitem_t      *items;
	int            n, cap;          /* slots used (free ones included) / allocated */
	int            next;            /* where the next scan starts: ready fds take turns */
	struct epoll  *all_next;        /* every epoll, for epoll_file_release */
} epoll_t;

static epoll_t   *epoll_all;
static spinlock_t epoll_all_lock = SPINLOCK_INIT;

/* A file's last reference went: no epoll watches it any more. Called from fput
 * only for a file some epoll watched (f->epoll_refs). */
void epoll_file_release(vfs_file_t *f)
{
	uint64_t a = spin_lock_irq(&epoll_all_lock);
	for (epoll_t *ep = epoll_all; ep && __atomic_load_n(&f->epoll_refs, __ATOMIC_ACQUIRE); ep = ep->all_next) {
		uint64_t l = spin_lock_irq(&ep->lock);
		for (int i = 0; i < ep->n; i++)
			if (ep->items[i].file == f) {
				ep->items[i].file = NULL;
				__atomic_sub_fetch(&f->epoll_refs, 1, __ATOMIC_ACQ_REL);
			}
		spin_unlock_irq(&ep->lock, l);
	}
	spin_unlock_irq(&epoll_all_lock, a);
}

/* A reference on a watch's file if it is still alive, under ep->lock: a file
 * whose count already reached 0 is being released and is skipped. */
static vfs_file_t *epitem_pin(epitem_t *it)
{
	vfs_file_t *f = it->file;
	if (!f) return NULL;
	uint32_t c = __atomic_load_n(&f->refcount, __ATOMIC_ACQUIRE);
	while (c) {
		if (__atomic_compare_exchange_n(&f->refcount, &c, c + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return f;
	}
	return NULL;
}

static int epoll_close(vfs_file_t *file)
{
	epoll_t *ep = (epoll_t *)file->inode->priv;
	uint64_t a = spin_lock_irq(&epoll_all_lock);
	for (epoll_t **pp = &epoll_all; *pp; pp = &(*pp)->all_next)
		if (*pp == ep) { *pp = ep->all_next; break; }
	spin_unlock_irq(&epoll_all_lock, a);
	for (int i = 0; i < ep->n; i++)
		if (ep->items[i].file) __atomic_sub_fetch(&ep->items[i].file->epoll_refs, 1, __ATOMIC_ACQ_REL);
	kfree(ep->items);
	kfree(ep);
	file->inode->priv = NULL;   /* vfs_close frees the inode (avoid double free) */
	return 0;
}

static int epoll_poll(vfs_file_t *f);
static vfs_fops_t epoll_fops = { .close = epoll_close, .poll = epoll_poll, .anon_name = "[eventpoll]" };

/* Pins the epoll file: epoll_close frees the watch table, and a sibling thread
 * can close epfd during a wait. Release with fput(*held). */
static epoll_t *epfd_get(int epfd, vfs_file_t **held)
{
	process_t  *p = task_current();
	vfs_file_t *f = p->fds ? fget(p->fds, epfd) : NULL;
	if (!f) return NULL;
	if (!f->inode || f->inode->fops != &epoll_fops) { fput(f); return NULL; }
	*held = f;
	return (epoll_t *)f->inode->priv;
}

/* Why epfd_get failed: no such fd, or one that is not an epoll */
static long epfd_errno(int epfd)
{
	process_t *p = task_current();
	return p->fds && fd_get(p->fds, epfd) ? -EINVAL : -EBADF;
}

static int file_is_epoll(vfs_file_t *f) { return f && f->inode && f->inode->fops == &epoll_fops; }

/* Watching epoll t from ep: a way back to ep is a cycle (ELOOP), and a chain of
 * more than 5 epolls is EINVAL, as on Linux. Followed through the files t
 * watches, each pinned while it is looked into. */
#define EPOLL_MAX_NESTS 4
static long epoll_check_nest(epoll_t *ep, epoll_t *t, int depth)
{
	if (t == ep) return -ELOOP;
	if (depth > EPOLL_MAX_NESTS) return -EINVAL;
	for (int i = 0; ; i++) {
		uint64_t l = spin_lock_irq(&t->lock);
		if (i >= t->n) { spin_unlock_irq(&t->lock, l); return 0; }
		vfs_file_t *f = file_is_epoll(t->items[i].file) ? epitem_pin(&t->items[i]) : NULL;
		spin_unlock_irq(&t->lock, l);
		if (!f) continue;
		long r = epoll_check_nest(ep, (epoll_t *)f->inode->priv, depth + 1);
		fput(f);
		if (r) return r;
	}
}

static long sys_epoll_create1(int flags)
{
	if (flags & ~O_CLOEXEC) return -EINVAL;
	epoll_t *ep = kmalloc(sizeof(*ep));
	if (!ep) return -ENOMEM;
	memset(ep, 0, sizeof(*ep));
	ep->lock = (spinlock_t)SPINLOCK_INIT;

	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) { kfree(ep); return -ENOMEM; }
	memset(in, 0, sizeof(*in));
	in->fops     = &epoll_fops;
	in->priv     = ep;
	in->refcount = 1;

	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) { kfree(ep); kfree(in); return -ENOMEM; }
	memset(f, 0, sizeof(*f));
	f->inode    = in;
	f->flags    = anon_file_flags(0);
	f->refcount = 0;   /* fd_alloc takes the +1; a single close() then frees */

	process_t *p = task_current();
	int fd = fd_alloc(p->fds, f);
	if (fd < 0) { kfree(f); kfree(ep); kfree(in); return fd == -1 ? -12 : fd; }
	if (flags & O_CLOEXEC) fd_set_cloexec(p->fds, fd, 1);
	uint64_t a = spin_lock_irq(&epoll_all_lock);
	ep->all_next = epoll_all;
	epoll_all = ep;
	spin_unlock_irq(&epoll_all_lock, a);
	return fd;
}

/* The slot watching (file, fd), -1 if none. ep->lock held. */
static int epitem_find(epoll_t *ep, vfs_file_t *file, int fd)
{
	for (int i = 0; i < ep->n; i++)
		if (ep->items[i].file == file && ep->items[i].fd == fd) return i;
	return -1;
}

/* A free slot, growing the table if none (ep->lock dropped while allocating,
 * so the caller looks for an existing watch again after). -ENOSPC past the cap. */
static int epitem_slot(epoll_t *ep, uint64_t *l)
{
	for (;;) {
		for (int i = 0; i < ep->n; i++) if (!ep->items[i].file) return i;
		if (ep->n < ep->cap) return ep->n++;
		if (ep->cap >= EPOLL_WATCH_MAX) return -ENOSPC;
		int cap = ep->cap ? ep->cap * 2 : 16;
		spin_unlock_irq(&ep->lock, *l);
		epitem_t *nt = kmalloc((size_t)cap * sizeof(*nt));
		*l = spin_lock_irq(&ep->lock);
		if (!nt) return -ENOMEM;
		if (ep->cap >= cap) { spin_unlock_irq(&ep->lock, *l); kfree(nt); *l = spin_lock_irq(&ep->lock); continue; }
		memset(nt, 0, (size_t)cap * sizeof(*nt));
		if (ep->n) memcpy(nt, ep->items, (size_t)ep->n * sizeof(*nt));
		epitem_t *old = ep->items;
		ep->items = nt;
		ep->cap = cap;
		spin_unlock_irq(&ep->lock, *l);
		kfree(old);
		*l = spin_lock_irq(&ep->lock);
	}
}

static long epoll_ctl_do(epoll_t *ep, int op, int fd, vfs_file_t *file, linux_epoll_event_t ev)
{
	uint64_t l = spin_lock_irq(&ep->lock);
	int i = epitem_find(ep, file, fd);
	if (op == EPOLL_CTL_ADD) {
		if (i >= 0) { spin_unlock_irq(&ep->lock, l); return -EEXIST; }
		int s = epitem_slot(ep, &l);
		if (s < 0) { spin_unlock_irq(&ep->lock, l); return s; }
		if (epitem_find(ep, file, fd) >= 0) { spin_unlock_irq(&ep->lock, l); return -EEXIST; }
		epitem_t *it = &ep->items[s];
		memset(it, 0, sizeof(*it));
		it->file = file;
		it->fd   = fd;
		it->ev   = ev.events;
		it->data = ev.data;
		__atomic_add_fetch(&file->epoll_refs, 1, __ATOMIC_ACQ_REL);
		spin_unlock_irq(&ep->lock, l);
		return 0;
	}
	if (i < 0) { spin_unlock_irq(&ep->lock, l); return -ENOENT; }
	if (op == EPOLL_CTL_DEL) {
		ep->items[i].file = NULL;
		__atomic_sub_fetch(&file->epoll_refs, 1, __ATOMIC_ACQ_REL);
	} else {   /* EPOLL_CTL_MOD: re-arm clears edge state */
		ep->items[i].ev = ev.events;
		ep->items[i].disarmed = 0;
		ep->items[i].data = ev.data;
		ep->items[i].last_ready = 0;
	}
	spin_unlock_irq(&ep->lock, l);
	return 0;
}

static long sys_epoll_ctl(int epfd, int op, int fd, linux_epoll_event_t *uevent)
{
	if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD) return -EINVAL;
	linux_epoll_event_t ev = {0};
	if (op != EPOLL_CTL_DEL && copy_from_user(&ev, uevent, sizeof(ev)) != 0)
		return -EFAULT;
	vfs_file_t *held, *target = NULL;
	epoll_t *ep = epfd_get(epfd, &held);
	if (!ep) return epfd_errno(epfd);
	long r = 0;
	if (fd == epfd) r = -EINVAL;
	else if (!(target = fget(task_current()->fds, fd))) r = -EBADF;
	else if (op == EPOLL_CTL_ADD) {
		/* a file or directory opened by its path is always ready: Linux will
		 * not watch it. Anonymous inodes (io_uring's) may say S_IFREG too. */
		mode_t m = target->inode ? target->inode->mode : 0;
		int pollable = target->inode && target->inode->fops && target->inode->fops->poll;
		/* Linux do_epoll_ctl: -EPERM unless file_can_poll(). memfd and the
		 * null/zero/full devices have no poll method there either. */
		if (target->inode && target->inode->memfd) r = -EPERM;
		else if (!pollable && target->inode && target->inode->fops && target->inode->fops->no_poll) r = -EPERM;
		else if ((S_ISREG(m) || S_ISDIR(m)) && !pollable && target->path[0] == '/') r = -EPERM;
		else if (file_is_epoll(target)) r = epoll_check_nest(ep, (epoll_t *)target->inode->priv, 1);
	}
	if (!r) r = epoll_ctl_do(ep, op, fd, target, ev);
	if (target) fput(target);
	fput(held);
	return r;
}

/* What the watch's file is ready for, from its poll fop (always ready without one) */
static int file_poll_bits(vfs_file_t *f)
{
	if (!f->inode || !f->inode->fops || !f->inode->fops->poll) return 0x0005;
	poll_note_key(f->inode->fops->poll_keyed ? f->inode->priv : NULL);
	return f->inode->fops->poll(f);
}

/* One watch looked at: the events to report (0 for none). ep->lock is not
 * held across the poll fop, which may block or take other locks. With consume
 * 0 nothing is recorded: the edge state and EPOLLONESHOT stay for the next
 * epoll_wait (an epoll fd polled from another poll or epoll only peeks). */
static uint32_t epitem_eval(epoll_t *ep, int i, uint64_t *data, int consume)
{
	uint64_t l = spin_lock_irq(&ep->lock);
	/* a watch with no events still reports EPOLLERR and EPOLLHUP, as Linux:
	 * systemd-logind watches tty0/active so (events 0) and a VT switch is the
	 * error its sysfs_notify raises; read as "disarmed", it never started a
	 * getty on the VT brought in front */
	if (i >= ep->n || !ep->items[i].file || ep->items[i].disarmed) { spin_unlock_irq(&ep->lock, l); return 0; }
	vfs_file_t *f = epitem_pin(&ep->items[i]);
	uint32_t want = ep->items[i].ev;
	spin_unlock_irq(&ep->lock, l);
	if (!f) return 0;
	uint64_t gen = poll_gen, gin = 0, gout = 0;
	int bits = file_poll_bits(f);
	int own = (want & EPOLLET) && f->inode && f->inode->fops && f->inode->fops->poll_gens;
	if (own) f->inode->fops->poll_gens(f, &gin, &gout);
	l = spin_lock_irq(&ep->lock);
	uint32_t report = 0;
	epitem_t *it = i < ep->n ? &ep->items[i] : NULL;
	if (it && it->file == f) {   /* still the same watch */
		uint32_t r = 0;
		if ((it->ev & EPOLLIN)  && (bits & POLLIN))  r |= EPOLLIN;
		if ((it->ev & EPOLLOUT) && (bits & POLLOUT)) r |= EPOLLOUT;
		if ((it->ev & EPOLLRDHUP) && (bits & EPOLLRDHUP)) r |= EPOLLRDHUP;
		if ((it->ev & 0x0002) && (bits & 0x0002)) r |= 0x0002;   /* EPOLLPRI */
		if (bits & POLLHUP) r |= EPOLLHUP;   /* always reported (Linux) */
		if (bits & POLLERR) r |= EPOLLERR;
		int rep;
		if (it->ev & EPOLLET) {
			/* edge-trigger: newly ready bits, or new data after a read that left
			 * the file looking the same (the reader saw EAGAIN and sleeps until
			 * told, so a second arrival must count as an edge) */
			rep = (r & ~it->last_ready) != 0;
			if (own)   /* the file says which direction moved (Linux: the wakeup's key) */
				rep |= ((r & EPOLLIN) && gin != it->seen_in) || ((r & EPOLLOUT) && gout != it->seen_out);
			else
				rep |= r && gen != it->seen;
			if (consume) {
				it->last_ready = r;
				if (rep) { it->seen = gen; it->seen_in = gin; it->seen_out = gout; }
			}
		} else {
			rep = r != 0;   /* level-trigger: report whenever ready */
			if (consume) it->last_ready = 0;
		}
		if (rep) {
			report = r;
			*data = it->data;
			if (consume && (it->ev & EPOLLONESHOT)) it->disarmed = 1;   /* until re-armed with MOD */
		}
	}
	spin_unlock_irq(&ep->lock, l);
	fput(f);   /* outside ep->lock: a last fput takes it again (epoll_file_release) */
	return report;
}

static uint32_t epitem_scan(epoll_t *ep, int i, uint64_t *data) { return epitem_eval(ep, i, data, 1); }

/* An epoll fd is readable when one of its watches has an event to report, as
 * Linux's ep_eventpoll_poll: an edge-triggered watch already reported counts
 * no more. Without this it read as always ready, and a loop that watches an
 * epoll fd (sd-event over libmount's monitor, systemd's PID 1) never slept. */
static int epoll_poll(vfs_file_t *f)
{
	epoll_t *ep = f->inode ? (epoll_t *)f->inode->priv : NULL;
	if (!ep) return 0;
	uint64_t l = spin_lock_irq(&ep->lock);
	int n = ep->n;
	spin_unlock_irq(&ep->lock, l);
	for (int i = 0; i < n; i++) {
		uint64_t d;
		if (epitem_eval(ep, i, &d, 0)) return 0x0001 | 0x0040;   /* POLLIN | POLLRDNORM */
	}
	return 0;
}

/* Linux's EP_MAX_EVENTS: more than fit in an int's worth of bytes is EINVAL */
#define EP_MAX_EVENTS ((int)(0x7fffffff / sizeof(linux_epoll_event_t)))

static long epoll_wait_events(int epfd, linux_epoll_event_t *uevents, int maxevents,
                              uint64_t end)
{
	if (!uevents || maxevents <= 0 || maxevents > EP_MAX_EVENTS) return -EINVAL;
	if (!access_ok(uevents, (size_t)maxevents * sizeof(linux_epoll_event_t))) return -EFAULT;
	vfs_file_t *held;
	epoll_t *ep = epfd_get(epfd, &held);
	if (!ep) return epfd_errno(epfd);

	int ready = 0;
	linux_epoll_event_t *kev = NULL;
	int kcap = 0;
	while (1) {
		poll_arm_scan();
		ready = 0;
		uint64_t l = spin_lock_irq(&ep->lock);
		int n = ep->n, first = n ? ep->next % n : 0;
		spin_unlock_irq(&ep->lock, l);
		int want = maxevents < n ? maxevents : n;
		if (want > kcap) {   /* no more can be ready than there are watches */
			kfree(kev);
			kev = kmalloc((size_t)want * sizeof(*kev));
			if (!kev) { fput(held); return -ENOMEM; }
			kcap = want;
		}
		/* start after the last watch reported, as Linux rotates its ready list:
		 * with more ready than maxevents, every one gets its turn */
		int last = -1;
		for (int k = 0; k < n && ready < want; k++) {
			int i = (first + k) % n;
			uint64_t data = 0;
			uint32_t r = epitem_scan(ep, i, &data);
			if (!r) continue;
			kev[ready].events = r;
			kev[ready].data   = data;
			ready++;
			last = i;
		}
		if (last >= 0) { l = spin_lock_irq(&ep->lock); ep->next = last + 1; spin_unlock_irq(&ep->lock, l); }
		if (ready > 0 || wait_over(end)) break;
		if (task_has_actionable_signal()) { kfree(kev); fput(held); return -EINTR; }
		poll_block_ns(end);
	}

	if (ready && copy_to_user(uevents, kev, (size_t)ready * sizeof(*kev)) != 0) ready = -14;
	kfree(kev);
	fput(held);
	return ready;
}

static long sys_epoll_pwait(int epfd, linux_epoll_event_t *uevents, int maxevents,
                            int timeout_ms, void *sigmask, size_t sigsetsize)
{
	if (sigmask && !sigset_size_ok(sigsetsize)) return -EINVAL;
	if (sigmask) {
		long m = wait_mask_enter(sigmask);
		if (m) return m;
	}
	return wait_mask_leave(epoll_wait_events(epfd, uevents, maxevents, wait_end_ms(timeout_ms)));
}

/* epoll_pwait2: a timespec instead of milliseconds (NULL waits forever), kept
 * in nanoseconds, so a short wait is neither a poll nor rounded to a tick. */
static long sys_epoll_pwait2(int epfd, linux_epoll_event_t *uevents, int maxevents,
                             const linux_timespec_t *ts, void *sigmask, size_t sigsetsize)
{
	if (sigmask && !sigset_size_ok(sigsetsize)) return -EINVAL;
	uint64_t end = WAIT_FOREVER;
	if (ts) {   /* in nanoseconds, not rounded to milliseconds */
		linux_timespec_t k;
		if (copy_from_user(&k, ts, sizeof(k)) != 0) return -EFAULT;
		if (k.tv_sec < 0 || k.tv_nsec < 0 || k.tv_nsec >= 1000000000) return -EINVAL;
		end = wait_end_ts(&k);
	}
	if (sigmask) {
		long m = wait_mask_enter(sigmask);
		if (m) return m;
	}
	return wait_mask_leave(epoll_wait_events(epfd, uevents, maxevents, end));
}

/* ── symlink / readlink ───────────────────────────────────── */

static long sys_symlink(const char *t, const char *lp)
{
	char *kt = kmalloc(PATH_MAX);
	if (!kt) return -ENOMEM;
	char *klp = kmalloc(PATH_MAX);
	if (!klp) { kfree(kt); return -ENOMEM; }
	long ret;
	int r;
	if ((r = copy_path_from_user(kt, t)) || (r = resolve_path(klp, AT_FDCWD, lp)))
		ret = r;
	else
		ret = vfs_symlink(kt, klp);
	kfree(kt); kfree(klp);
	return ret;
}
static long sys_symlinkat(const char *t, int d, const char *lp)
{
	char *kt = kmalloc(PATH_MAX);
	if (!kt) return -ENOMEM;
	char *klp = kmalloc(PATH_MAX);
	if (!klp) { kfree(kt); return -ENOMEM; }
	long ret;
	int r;
	if ((r = copy_path_from_user(kt, t)) || (r = resolve_path(klp, d, lp)))
		ret = r;
	else
		ret = vfs_symlink(kt, klp);
	kfree(kt); kfree(klp);
	return ret;
}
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
			    : (r = resolve_path(kn, nd, n)) ? r : vfs_link_file(fl, kn);
			fput(fl);
			kfree(ko); kfree(kn);
			return ret;
		}
		if (fl) fput(fl);
	}
	if ((r = resolve_path(ko, od, o)) || (r = resolve_path(kn, nd, n)))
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
	int r = resolve_path_existing(kp, AT_FDCWD, p);
	if (r) return r;
	return vfs_chmod(kp, m);
}
static long sys_fchmod(int fd, mode_t m)
{
	process_t *proc = task_current();
	vfs_file_t *f = fd_get(proc->fds, fd);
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
	int r = resolve_path_existing(kp, d, p);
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
	int r = resolve_path_existing(kp, AT_FDCWD, p);
	if (r) return r;
	return vfs_chown(kp, u, g);
}
static long sys_fchown(int fd, uid_t u, gid_t g)
{
	process_t *proc = task_current();
	vfs_file_t *f = (proc && proc->fds) ? fd_get(proc->fds, fd) : NULL;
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
		fs_path_t *cwd = fs_cwd_get(proc->fs);
		*r = chmod ? vfs_chmod(cwd->s, m) : vfs_chown(cwd->s, u, g);
		fs_path_put(cwd);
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
	int r = resolve_path_existing(kp, d, p);
	if (r) return r;
	return (flags & AT_SYMLINK_NOFOLLOW) ? vfs_lchown(kp, u, g) : vfs_chown(kp, u, g);
}

/* ── read / write / open / stat ──────────────────────────────────────────────
 * Thin wrappers over the VFS: validate the user pointer, then call vfs_*.
 * writev/readv loop over iovecs reusing the single-buffer paths; sendfile
 * copies in-kernel between two fds. resolve_path (sys/syscall_fs.c) turns a
 * dirfd + user path into a kernel path for the path-based opens.
 * ───────────────────────────────────────────────────────────────────────── */

static long write_piece(int fd, const void *buf, size_t len)
{
	if (!access_ok(buf, len)) return -EFAULT;
	return vfs_write(fd, buf, len);
}

static long read_piece(int fd, void *buf, size_t len)
{
	if (!access_ok(buf, len)) return -EFAULT;
	return vfs_read(fd, buf, len);
}

static long sys_write(int fd, const void *buf, size_t len) { return task_io_called(write_piece(fd, buf, len), 1); }
static long sys_read(int fd, void *buf, size_t len)        { return task_io_called(read_piece(fd, buf, len), 0); }

/* writev to a pipe of at most what the pipe takes atomically (PIPE_BUF_SIZE - 1,
 * pipe_write's rule) is one write, as on Linux: gathered here and written once.
 * Written iovec by iovec, a reader could take the first part and close the pipe
 * before the rest came, and the writer died of SIGPIPE although its whole record
 * was sent (musl's printf ends a line with a two-iovec writev). 1: handled. */
static int writev_pipe_atomic(int fd, const iovec_t *iov, int cnt, long *ret)
{
	process_t *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);
	if (!f) return 0;
	int fifo = f->inode && S_ISFIFO(f->inode->mode);
	fput(f);
	if (!fifo || cnt < 2 || cnt > 8) return 0;   /* stdio uses 2 */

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
	*ret = vfs_kwrite_fd(fd, kbuf, total);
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
static long iov_check(int fd, const iovec_t *iov, int cnt)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return -EBADF;
	fput(f);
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
 * its own kmsg record, and four console lines. Up to 64 KiB (a record file
 * refuses more anyway). Returns 1 when it handled the call (*ret set). */
#define WRITEV_RECORD_MAX 65536
static int writev_record(int fd, const iovec_t *iov, int cnt, long *ret)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return 0;
	int rec = f->inode && f->inode->fops && f->inode->fops->write_record;
	fput(f);
	if (!rec || cnt < 2) return 0;
	size_t total = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) { *ret = -EFAULT; return 1; }
		if (v.iov_len > WRITEV_RECORD_MAX - total) { *ret = -EINVAL; return 1; }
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
	*ret = vfs_kwrite_fd(fd, kbuf, off);
	kfree(kbuf);
	return 1;
}

static long writev_pieces(int fd, const iovec_t *iov, int cnt)
{
	long want = iov_check(fd, iov, cnt);
	if (want <= 0) return want;

	long total = 0;
	if (writev_pipe_atomic(fd, iov, cnt, &total)) return total;
	if (writev_record(fd, iov, cnt, &total)) return total;
	if (fd_is_socket(fd)) {   /* one message, not one per piece */
		total = sock_writev(fd, iov, cnt);
		task_io_moved(total, 1);
		return total;
	}
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return total ? total : -EFAULT;
		if (v.iov_len == 0) continue;
		long r = write_piece(fd, v.iov_base, v.iov_len);
		if (r < 0) return total ? total : r;
		total += r;
		if ((size_t)r < v.iov_len) break;   /* later iovecs must not overtake the gap */
	}
	return total;
}

static long sys_writev(int fd, const iovec_t *iov, int cnt) { return task_io_called(writev_pieces(fd, iov, cnt), 1); }

static long sys_sendfile(int out_fd, int in_fd, long *offset, size_t count)
{
	KBUF(buf, 4096);
	if (!buf) return -ENOMEM;
	size_t sent = 0;
	long err = 0;
	process_t *p = task_current();
	vfs_file_t *in = fget(p->fds, in_fd);
	if (!in) return -EBADF;
	/* bytes read from these cannot be put back if the write side then fails */
	mode_t m = in->inode->mode;
	int stream = !S_ISREG(m) && !S_ISBLK(m) && !S_ISCHR(m);
	int in_wronly = (in->flags & 3) == O_WRONLY;
	fput(in);
	vfs_file_t *out = fget(p->fds, out_fd);
	mode_t om = out ? out->inode->mode : 0;   /* access mode as vfs_write checks it */
	int out_rdonly = out && (S_ISREG(om) || S_ISBLK(om) || S_ISCHR(om) || S_ISFIFO(om)) &&
	                 (out->flags & 3) == O_RDONLY;
	if (out) fput(out);
	if (!out || out_rdonly || in_wronly) return -EBADF;
	if (stream) return -EINVAL;
	/* With an offset the read starts there and in_fd's own position stays */
	long pos = 0, start = 0;
	if (offset) {
		if (copy_from_user(&start, offset, sizeof(start)) != 0) return -EFAULT;
		if (start < 0) return -EINVAL;
		pos = (long)vfs_seek(in_fd, 0, 1);
		vfs_seek(in_fd, start, 0);
	}
	/* /dev/zero to /dev/null never runs dry: stop at Linux's MAX_RW_COUNT and on
	 * a signal, or this loop cannot be killed */
	if (count > 0x7ffff000UL) count = 0x7ffff000UL;
	while (sent < count) {
		if (task_has_actionable_signal()) { err = -4; break; }
		cond_resched();   /* the kernel is not preemptible: a long copy shares the CPU */
		size_t n = count - sent;
		if (n > 4096) n = 4096;
		long r = vfs_kread_fd(in_fd, buf, n);
		if (r <= 0) { err = r; break; }
		long w = vfs_kwrite_fd(out_fd, buf, (size_t)r);
		if (w < r) {
			if (w < 0) err = w;
			else sent += (size_t)w;
			vfs_seek(in_fd, (w < 0 ? 0 : w) - r, 1);
			break;
		}
		sent += (size_t)w;
	}
	if (offset) {
		long off = start + (long)sent;
		vfs_seek(in_fd, pos, 0);
		if (copy_to_user(offset, &off, sizeof(off)) != 0 && !sent) return -EFAULT;
	}
	return task_io_called(task_io_called(sent ? (long)sent : err, 0), 1);
}

static long readv_pieces(int fd, const iovec_t *iov, int cnt)
{
	long want = iov_check(fd, iov, cnt);
	if (want <= 0) return want;

	long total = 0;
	for (int i = 0; i < cnt; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return total ? total : -EFAULT;
		if (v.iov_len == 0) continue;
		long r = read_piece(fd, v.iov_base, v.iov_len);
		if (r < 0) return total ? total : r;
		total += r;
		if ((size_t)r < v.iov_len) break;   /* a further read could block with data in hand */
	}
	return total;
}

static long sys_readv(int fd, const iovec_t *iov, int cnt) { return task_io_called(readv_pieces(fd, iov, cnt), 0); }

static long proc_fd_reopen(const char *kp, int flags, int pipes_only);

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

/* May open(/proc/self/fd/N, flags) make a new open of of's file? The reopen
 * path is reached exactly where the walk could not check again (an unlinked
 * file, a path from another root, another process's /proc entry), so this is
 * that check, as Linux's may_open makes it on the file the magic link names:
 * the caller's own permission on the inode for the access it asks (O_TRUNC
 * asks for write), and what the open file's mount and inode say for any write
 * (EROFS, ETXTBSY), exactly what a walk to the file would check at its end.
 * The original open's mode does not count, nor its O_APPEND (that belongs to
 * the open file description; Linux keeps appending only for an append-only
 * inode, which Ranix has not): a read-only descriptor reopens read-write when
 * the caller may write the file itself, and never when it may not, so a
 * descriptor of root's file handed to a user gives the user nothing it could
 * not have opened by name. Directory search on the way is not checked: holding
 * the descriptor is the proof (Linux the same). /proc/<pid>/mem and the other
 * ptrace-gated files check the caller again at every read and write.
 * 0 or the errno. (Ranix has no O_PATH; if it gets one, an O_PATH original
 * allows nothing here, while flags & 3 would read it as RDONLY.) */
static int reopen_check(vfs_file_t *of, int flags)
{
	int want = flags & 3;
	int writes = want != O_RDONLY || (flags & O_TRUNC);
	if (flags & O_DIRECTORY) return -ENOTDIR;                 /* only regular files come here */
	if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
	if (writes && (of->mnt_flags & MS_RDONLY) && vfs_ro_applies(of->inode->mode)) return -EROFS;
	if (writes && vfs_inode_write_busy(of->inode)) return -ETXTBSY;   /* swap's blocks, a running image */
	int r = vfs_may_open(of->inode, (flags & O_TRUNC) && want == O_RDONLY ? O_RDWR : want);
	if (!r) r = vfs_open_iflags_refused(of->inode, flags);
	if (!r) {   /* Landlock: the rights the open asks, on the file's own path */
		uint64_t ll = (want != O_WRONLY ? LANDLOCK_ACCESS_FS_READ_FILE : 0) |
		              (want != O_RDONLY ? LANDLOCK_ACCESS_FS_WRITE_FILE : 0) |
		              ((flags & O_TRUNC) ? LANDLOCK_ACCESS_FS_TRUNCATE : 0);
		r = vfs_ll_check_file(of, ll);
	}
	return r;
}

/* /proc/self/fd/N opens the file itself, not a path to it: a memfd has none, an
 * unlinked file has none left. O_CREAT without O_EXCL comes here too (the VFS
 * makes nothing for a procfs fd link) and opens the file, as on Linux. */
static long proc_fd_reopen(const char *kp, int flags, int pipes_only)
{
	const char *p = kp;
	process_t *cur = task_current();
	/* devfs's links to /proc/self/fd/0..2 (a pipe on the fd has no path to follow) */
	if (!strcmp(p, "/dev/stdin")) p = "0";
	else if (!strcmp(p, "/dev/stdout")) p = "1";
	else if (!strcmp(p, "/dev/stderr")) p = "2";
	else if (strncmp(p, "/dev/fd/", 8) == 0) {   /* the standard link to /proc/self/fd */
		p += 8;
	} else if (strncmp(p, "/proc/", 6) != 0) {
		return -ENOENT;
	} else if (strncmp(p + 6, "self/fd/", 8) == 0) {
		p += 14;
	} else {
		p += 6;
		long pid = 0;
		while (*p >= '0' && *p <= '9') pid = pid * 10 + (*p++ - '0');
		if (pid != task_vpid(cur) && pid != (long)cur->tgid) return -ENOENT;
		if (strncmp(p, "/fd/", 4) != 0) return -ENOENT;
		p += 4;
	}
	int n = 0;
	if (*p < '0' || *p > '9') return -ENOENT;
	while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
	if (*p) return -ENOENT;
	/* pinned: a sibling thread's close must not free it (and its inode) under us */
	vfs_file_t *of = fget_raw(cur->fds, n);
	if (!of) return -ENOENT;
	/* a file, or a pipe or FIFO: a new open of the same, as Linux */
	if (!of->inode || !(S_ISREG(of->inode->mode) || S_ISFIFO(of->inode->mode))) { fput(of); return -ENOENT; }
	/* after ENXIO only a pipe or a memfd: that is the open naming no file of
	 * this tree (a chroot's copy behind fd/N), and it stays refused. A memfd
	 * has no name in any tree either, and Linux reopens it this way (LTP
	 * memfd_create01: open(/proc/self/fd/N) was ENXIO) */
	if (pipes_only && !S_ISFIFO(of->inode->mode) && !of->inode->memfd) { fput(of); return -ENXIO; }
	int anon = vfs_is_anon_pipe(of->inode);   /* frees its own inode: no open count on it */
	int deny = reopen_check(of, flags);
	if (deny) { fput(of); return deny; }
	if (flags & O_TRUNC) {                  /* allowed above: the file itself is truncated */
		vfs_inode_t *in = of->inode;
		/* a memfd sealed against shrinking refuses it, as Linux (shmem_setattr:
		 * the size seals; F_SEAL_WRITE alone lets a truncate through) */
		int tr = vfs_seal_resize(in, 0) ? -EPERM : 0;
		if (!tr) tr = in->iops && in->iops->truncate ? in->iops->truncate(in, 0) : 0;
		if (tr) { fput(of); return tr; }
	}
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) { fput(of); return -ENOMEM; }
	memset(f, 0, sizeof(*f));
	f->inode = of->inode;
	f->flags = flags & ~O_OPEN_ONLY;   /* O_CLOEXEC is the fd's, set below */
	/* the same file on the same mount: its st_dev (fstat), read-only mount,
	 * name and root, and its own hold on the block device (file_free drops it) */
	f->mnt_flags   = of->mnt_flags;
	f->sdev        = of->sdev;
	f->opened_root = of->opened_root;
	memcpy(f->path, of->path, sizeof(f->path));
	f->bdev = of->bdev;
	if (f->bdev) block_get(f->bdev);
	if (!anon) atomic_fetch_add32((volatile uint32_t *)&f->inode->open_refs, 1);
	vfs_file_t *keep = anon ? of : 0;    /* a pipe: its end held until the count is taken */
	if (!anon) fput(of);                 /* the new open holds the inode now */
	/* a new open of the file: its filesystem counts it as one, close uncounts it */
	vfs_fops_t *ops = f->inode->fops;
	int orc = ops && ops->open ? ops->open(f->inode, f, f->flags) : 0;
	int fd = orc ? orc : fd_alloc(cur->fds, f);
	if (keep) fput(keep);
	if (fd < 0) {
		vfs_inode_t *in = f->inode;          /* a pipe's close clears f->inode */
		if (!orc && ops && ops->close) ops->close(f);
		if (!anon) vfs_inode_put(in);        /* the file may have been closed meanwhile */
		if (f->bdev) block_put(f->bdev);
		kfree(f);
		return fd == -1 ? -12 : fd;
	}
	if (flags & 02000000) fd_set_cloexec(cur->fds, fd, 1);
	return fd;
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
		/* "name/" is a directory: O_CREAT (which makes files) is EISDIR, or
		 * ENOTDIR where a file already is; otherwise it must open a directory */
		if (flags & O_CREAT) {
			vfs_stat_t vs = {0};
			if (vfs_stat(kpath, &vs) != 0 || S_ISDIR(vs.mode)) return -EISDIR;
			return -ENOTDIR;
		}
		flags |= O_DIRECTORY;
	}
	long fd = vfs_open(kpath, flags, mode);
	if (fd == -2 || fd == -1 || fd == -ENXIO) {   /* ENXIO: maybe the link names a pipe */
		long re = proc_fd_reopen(kpath, flags, fd == -ENXIO);
		if (fd == -ENXIO && re == -ENOENT) return fd;
		if (re != -2) return re;
	}
	return fd;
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
	unsigned int cap = (unsigned int)p->fds->cap;
	unsigned int hi  = (last >= cap) ? (cap ? cap - 1 : 0) : last;
	for (unsigned int fd = first; fd < cap && fd <= hi; fd++) {
		if (flags & 4u) {                       /* CLOSE_RANGE_CLOEXEC */
			if (fd_get_raw(p->fds, (int)fd)) fd_set_cloexec(p->fds, (int)fd, 1);
		} else {
			vfs_close((int)fd);                 /* already-closed fds return -1, ignored */
		}
	}
	return 0;
}

static long sys_lseek(int fd, off_t off, int whence)
{
	return (long)vfs_seek(fd, off, whence);
}

static long sys_fstat(int fd, linux_stat_t *st)
{
	process_t  *p = task_current();
	vfs_file_t *f = fget_raw(p->fds, fd);
	if (!f) return -EBADF;
	linux_stat_t ks;
	memset(&ks, 0, sizeof(ks));

	vfs_stat_t vs;
	vfs_inode_getattr(f->inode, &vs);   /* as stat: procfs needs its mode through fstat too */

	uint32_t f_sdev = f->sdev;
	fput(f);
	ks.st_atime_sec = vs.atime; ks.st_atime_nsec = vs.atime_nsec;
	ks.st_mtime_sec = vs.mtime; ks.st_mtime_nsec = vs.mtime_nsec;
	ks.st_ctime_sec = vs.ctime; ks.st_ctime_nsec = vs.ctime_nsec;
	ks.st_dev     = f_sdev ? sdev_encode(f_sdev) : 1;
	ks.st_rdev    = vs.rdev;
	ks.st_mode    = vs.mode;
	ks.st_ino     = vs.ino;
	ks.st_size    = (int64_t)vs.size;
	ks.st_nlink   = vfs_stat_nlink(&vs);
	ks.st_uid     = from_kuid(current_user_ns(), vs.uid);   /* as the caller's namespace names it */
	ks.st_gid     = from_kgid(current_user_ns(), vs.gid);
	ks.st_blksize = vfs_stat_blksize(&vs);
	ks.st_blocks  = vfs_stat_blocks(&vs);
	return copy_to_user(st, &ks, sizeof(ks)) ? -14 : 0;
}

