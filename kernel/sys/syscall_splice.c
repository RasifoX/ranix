/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* splice(2), tee(2) and vmsplice(2). Part of kernel/syscall.c, after
 * syscall_net.c, for its sockets. */

#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_ALL      0x0f          /* with MOVE, MORE and GIFT, hints that change nothing here */
#define SPLICE_MAX        0x7ffff000UL  /* Linux's MAX_RW_COUNT: an endless source and sink must stay killable */

/* The end of a splice that is no pipe. */
typedef struct {
	vfs_file_t *f;
	size_t message; /* its reads and writes are messages, each in one piece: the longest; 0 for a stream */
	off_t *pos;     /* where to read or write; NULL: at the file's own position, which moves */
} splice_file_t;

static long splice_file_io(const splice_file_t *e, uint8_t *run, size_t n, int write)
{
	int k = fop_kbuf_enter();   /* run is the kernel's memory */
	long r = write  ? vfs_file_write(e->f, run, n, e->pos) :
	         e->pos ? vfs_file_pread(e->f, run, n, *e->pos) : vfs_file_read(e->f, run, n);
	fop_kbuf_leave(k);
	if (r > 0 && e->pos && !write) *e->pos += r;
	return r;
}

/* Between two turns: 0 to go on, -EINTR when a signal waits. */
static long splice_pause(void)
{
	if (task_has_actionable_signal()) return -EINTR;
	cond_resched();
	return 0;
}

/* The three loops below move something and return, as on Linux: they wait for
 * the first byte and for room for it, never for more. */

static long splice_to_pipe(const splice_file_t *from, vfs_file_t *to, size_t len, int nonblock)
{
	/* a file or a disk is read until the pipe is full; of anything else a call
	 * takes one read: a message, a line of a terminal, what a stream has now */
	int again = S_ISREG(from->f->inode->mode) || S_ISBLK(from->f->inode->mode);
	size_t done = 0;
	long r = 0;
	uint8_t *run;
	while (done < len && !(r = splice_pause())) {
		ssize_t room = pipe_hold(to, 1, len - done, nonblock || done, from->message != 0, &run);
		if (room < 0) { r = room; break; }
		r = splice_file_io(from, run, (size_t)room, 0);
		pipe_release(to, 1, run, r > 0 ? (size_t)r : 0);
		if (r <= 0) break;
		done += (size_t)r;
		if (!again) break;
	}
	return done ? (long)done : r;
}

static long splice_from_pipe(vfs_file_t *from, const splice_file_t *to, size_t len, int nonblock)
{
	size_t done = 0;
	long r = 0;
	uint8_t *run;
	if (to->message && len > to->message) len = to->message;
	while (done < len && !(r = splice_pause())) {
		ssize_t n = pipe_hold(from, 0, len - done, nonblock || done, to->message != 0, &run);
		if (n <= 0) { r = n; break; }
		r = splice_file_io(to, run, (size_t)n, 1);
		pipe_release(from, 0, run, r > 0 ? (size_t)r : 0);
		if (r <= 0) break;
		done += (size_t)r;
		if (r < n || to->message) break;
	}
	return done ? (long)done : r;
}

/* Two pipes: the first is let go before the second is waited for, so that two
 * splices in a circle do not wait for each other. */
static long splice_pipes(vfs_file_t *from, vfs_file_t *to, size_t len, int nonblock)
{
	size_t done = 0;
	long r = 0;
	uint8_t *src, *dst;
	if ((from->flags | to->flags) & O_NONBLOCK) nonblock = 1;
	while (done < len && !(r = splice_pause())) {
		ssize_t n = pipe_hold(from, 0, len - done, nonblock || done, 0, &src);
		if (n <= 0) { r = n; break; }
		ssize_t room = pipe_hold(to, 1, (size_t)n, 1, 0, &dst);
		if (room > 0) {
			memcpy(dst, src, (size_t)room);
			pipe_release(to, 1, dst, (size_t)room);
			done += (size_t)room;
		}
		pipe_release(from, 0, src, room > 0 ? (size_t)room : 0);
		if (room == -EAGAIN && !done && !nonblock) {
			room = pipe_hold(to, 1, (size_t)n, 0, 0, &dst);
			if (room > 0) pipe_release(to, 1, dst, 0);
		}
		if (room < 0) { r = room; break; }
	}
	return done ? (long)done : r;
}

/* The longest message f takes in one write: a socket's, or a device's that says so
 * (/dev/fuse: an answer is one write, header and data) */
static size_t splice_message(vfs_file_t *f)
{
	if (vfs_file_takes_messages(f)) return SPLICE_MSG_MAX;
	return f->inode->fops && S_ISCHR(f->inode->mode) ? f->inode->fops->write_record : 0;
}

/* Of all sockets only a unix stream lets SPLICE_F_NONBLOCK speak for it too, as
 * measured on Linux: nothing to read is EAGAIN. */
static int unix_stream_is_dry(vfs_file_t *f)
{
	const socket_t *s = vfs_file_is_socket(f) ? (const socket_t *)f->inode->priv : NULL;
	return s && s->domain == AF_UNIX && s->type == SOCK_STREAM &&
	       !(f->inode->fops->poll(f) & (POLLIN | POLLHUP | POLLERR));
}

/* What splice may join, in Linux's order: 0 or the error. */
static long splice_check(vfs_file_t *fi, vfs_file_t *fo, int at_in, int at_out)
{
	/* the access mode counts first, as Linux's do_splice checks FMODE_READ and
	 * FMODE_WRITE before anything else: a directory or an inotify descriptor as
	 * the target is EBADF */
	if (!fi || !fo || (fi->flags & 3) == O_WRONLY || (fo->flags & 3) == O_RDONLY) return -EBADF;
	/* One end must be a pipe, and a pipe end takes no offset. Without that rule
	 * splice was a general copy: an unprivileged caller could pour 2 GB of
	 * /dev/zero into a file on the RAM-backed root in one call, in the kernel
	 * the whole time (found by test_fuzz: soft lockups, then the OOM killer).
	 * And not one pipe into itself. */
	void *pin = pipe_of(fi), *pout = pipe_of(fo);
	if ((!pin && !pout) || pin == pout) return -EINVAL;
	/* a file with no inode of its own (epoll, eventfd, timerfd, signalfd, a
	 * pidfd, io_uring...) has no splice_read or splice_write: EINVAL, as Linux,
	 * at once. Ranix went on to wait on the empty pipe at the other end, for
	 * ever (LTP splice07 hung at pipe -> epoll). Nor has a directory (it
	 * reached read and said EISDIR; LTP splice07). */
	vfs_file_t *f = pin ? fo : fi;
	const vfs_fops_t *ops = f->inode ? f->inode->fops : NULL;
	if (!ops || ops->anon_name || S_ISDIR(f->inode->mode) || !(pin ? ops->write != NULL : ops->read != NULL)) return -EINVAL;
	/* as Linux, not into a file opened O_APPEND: splice writes at a position
	 * (LTP splice03 wanted EINVAL, Ranix wrote) */
	if (!pout && (fo->flags & O_APPEND)) return -EINVAL;
	if ((pin && at_in) || (pout && at_out)) return -ESPIPE;
	/* a position is a file's or a disk's */
	if ((at_in || at_out) && !S_ISREG(f->inode->mode) && !S_ISBLK(f->inode->mode)) return -EINVAL;
	return 0;
}

static long sys_splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                       size_t len, unsigned int flags)
{
	if (!len) return 0;
	if (flags & ~SPLICE_F_ALL) return -EINVAL;
	if (len > SPLICE_MAX) len = SPLICE_MAX;
	int nonblock = flags & SPLICE_F_NONBLOCK;   /* of the pipe: the other file waits as its own flag says */
	off_t *user = off_in ? off_in : off_out, pos = 0;
	FDGET(rin, fd_in);
	FDGET(rout, fd_out);
	vfs_file_t *fi = rin.file, *fo = rout.file;
	long r = splice_check(fi, fo, off_in != NULL, off_out != NULL);
	if (!r && user && copy_from_user(&pos, user, sizeof(pos)) != 0) r = -EFAULT;
	if (!r && pos < 0) r = -EINVAL;
	if (!r) {
		int out = pipe_of(fi) != NULL;
		splice_file_t e = { .f = out ? fo : fi, .pos = user ? &pos : NULL };
		e.message = splice_message(e.f);
		if (out && pipe_of(fo))                       r = splice_pipes(fi, fo, len, nonblock);
		else if (out)                                 r = splice_from_pipe(fi, &e, len, nonblock);
		else if (nonblock && unix_stream_is_dry(e.f)) r = -EAGAIN;
		else                                          r = splice_to_pipe(&e, fo, len, nonblock);
		if (user && copy_to_user(user, &pos, sizeof(pos)) != 0) r = -EFAULT;
	}
	return r;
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
    FDGET(rin, fd_in);
    FDGET(rout, fd_out);
    vfs_file_t *fi = rin.file, *fo = rout.file;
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
    return r;
}

/* vmsplice(2): the caller's memory into a pipe (the write end) or out of it
 * (the read end); Ranix copies, as Linux does without SPLICE_F_GIFT. EBADF for
 * anything but a pipe, EINVAL past IOV_MAX segments. Ranix had none (ENOSYS:
 * LTP vmsplice01-04). */
static long sys_vmsplice(int fd, const void *uiov, unsigned long nr, unsigned int flags)
{
    if (nr > 1024) return -EINVAL;
    FDGET(ref, fd);
    vfs_file_t *f = ref.file;
    if (!f || !pipe_of(f)) return -EBADF;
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
    return done ? done : r;
}
