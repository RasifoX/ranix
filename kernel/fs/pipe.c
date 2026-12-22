/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/vfs.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/lib/string.h>
#include <kernel/config.h>
#include <kernel/hal.h>
#include <kernel/cgroup.h>
#include <kernel/errno.h>
#include <kernel/fscred.h>
#include <kernel/capabilities.h>


typedef struct {
    uint8_t      *buffer;
    uint32_t      size;        /* bytes the buffer holds: a power-of-two run of pages */
    int           order;       /* its buddy order */
    uint32_t      count;       /* bytes in it now; head and tail alone cannot tell full from empty */
    uint32_t      head;
    uint32_t      tail;
    uint32_t      readers;
    uint32_t      writers;
    /* a FIFO's: whose it is, how many files are open on it or being opened, and
     * the next in its hash chain (fifo_glock) */
    const void   *fifo_sb;
    uint64_t      fifo_ino;
    uint32_t      fifo_gen;
    uint32_t      fifo_files;
    void         *fifo_next;
    uint32_t      r_opens;     /* opens of each end so far: an opener waiting for the */
    uint32_t      w_opens;     /* other end sees one that came and already went (Linux) */
    spinlock_t    lock;
    mutex_t       rd_mutex;    /* one reader and one writer copy at a time, unlocked: */
    mutex_t       wr_mutex;    /* each owns the run of the ring it took (see pipe_read) */
    void         *cg;          /* cgroup paying for the buffer */
    wait_queue_t  rd_wait;
    wait_queue_t  wr_wait;
    wait_queue_t  open_wait;   /* FIFO open rendezvous (wait for the other end) */
    vfs_file_t   *async_rd;    /* the read end that asked for O_ASYNC, told when data comes */
    uint64_t      in_gen;      /* data arrived or the last writer left: an EPOLLIN edge */
    uint64_t      out_gen;     /* a page came free or the last reader left: an EPOLLOUT edge */
    uint8_t       polled;      /* poll, select or epoll has looked at it: readiness changes go to poll_wq */
    /* pipe2(O_DIRECT), Linux's packet mode: each write of up to PIPE_BUF is one
     * packet, a read takes one packet and drops what did not fit; at most
     * PIPE_PKT_MAX packets wait, as Linux's 16 pipe buffers */
    uid_t         acct_uid;    /* who pays the buffer's pages (pipe-user-pages-soft/hard) */
    uint32_t      acct_pages;
    uint8_t       packet;
    uint8_t       pk_head, pk_tail, pk_count;
    uint16_t      pk_len[16];
} pipe_t;

#define PIPE_PKT_MAX 16

/* The pipe of an open file: a FIFO's is the file's (fifo_open), another's its inode's */
static inline pipe_t *file_pipe(const vfs_file_t *file)
{
    return file->priv ? file->priv : file->inode->priv;
}

/* Readiness changes reach poll_wq only for a pipe someone polls. poll_notify_key
 * walks every poller in the system under one IRQs-off lock; a pipe nobody polls
 * (a shell pipeline, ctxsw's ping-pong) paid that on every write and read.
 * polled is set under pipe->lock by pipe_poll and pipe_poll_gens, which every
 * poller runs before it sleeps, and read after the writer's own pipe->lock
 * section: a poller that looked first is seen, one that looks later sees the data. */
static inline void pipe_notify(pipe_t *pipe)
{
    if (__atomic_load_n(&pipe->polled, __ATOMIC_ACQUIRE)) poll_notify_key(pipe);
}

/* The sleeper queued itself under pipe->lock (sleep_on_locked), and the change it
 * waits for was made under pipe->lock just before: a queue seen empty after that
 * section has nobody to wake, and anyone queued is woken outside pipe->lock. */
static inline void pipe_wake(wait_queue_t *q)
{
    if (__atomic_load_n(&q->first, __ATOMIC_ACQUIRE)) wake_up(q);
}

/* /proc/sys/fs/pipe-max-size: what F_SETPIPE_SZ grants without CAP_SYS_RESOURCE */
unsigned long pipe_max_size = 1048576;

/* A new pipe holds 64 KB, as on Linux; without CAP_SYS_RESOURCE no more than
 * pipe-max-size allows. If 64 KB of contiguous memory is not there, one page. */
#define PIPE_DEF_ORDER 4

/* fs.pipe-user-pages-soft/-hard, as Linux: the pages of pipe buffers one user
 * (real uid) holds. Past the soft limit an unprivileged user's new pipe gets 2
 * pages, past the hard one (0: none) it gets none (ENFILE); F_SETPIPE_SZ past
 * either is EPERM. A user beyond the table's slots goes uncounted. */
unsigned long pipe_user_pages_soft = 16384;
unsigned long pipe_user_pages_hard = 0;
#define PIPE_USERS 128
static struct { uid_t uid; unsigned long pages; } pipe_users[PIPE_USERS];
static spinlock_t pipe_users_lock = SPINLOCK_INIT;

/* add delta to uid's pages: the new total (0 when the table has no room) */
static unsigned long pipe_account(uid_t uid, long delta)
{
    unsigned long total = 0;
    uint64_t f = spin_lock_irq(&pipe_users_lock);
    int slot = -1, freeslot = -1;
    for (int i = 0; i < PIPE_USERS; i++) {
        if (pipe_users[i].pages && pipe_users[i].uid == uid) { slot = i; break; }
        if (!pipe_users[i].pages && freeslot < 0) freeslot = i;
    }
    if (slot < 0 && delta > 0 && freeslot >= 0) { slot = freeslot; pipe_users[slot].uid = uid; }
    if (slot >= 0) {
        long v = (long)pipe_users[slot].pages + delta;
        pipe_users[slot].pages = v > 0 ? (unsigned long)v : 0;
        total = pipe_users[slot].pages;
    }
    spin_unlock_irq(&pipe_users_lock, f);
    return total;
}

static int pipe_user_unprivileged(void)
{
    process_t *c = task_current();
    return !capable_task(c, CAP_SYS_RESOURCE) && !capable_task(c, CAP_SYS_ADMIN);
}
/* writable for poll: a page free (Linux's page slots, POSIX's PIPE_BUF). Under pipe->lock. */
static int pipe_writable(const pipe_t *pipe)
{
    uint32_t free = pipe->size - pipe->count;
    return free >= PIPE_BUF_SIZE || free == pipe->size;
}

/* n bytes of the ring from pos, out to buf or in from it, in at most two runs:
 * size is a power of two. A byte loop with a % per byte took 1.4 ms per 64 KB,
 * 96x Linux. */
static void ring_copy(pipe_t *pipe, uint32_t pos, uint8_t *buf, uint32_t n, int in)
{
    uint32_t a = pipe->size - pos;
    if (a > n) a = n;
    if (in) {
        memcpy(pipe->buffer + pos, buf, a);
        memcpy(pipe->buffer, buf + a, n - a);
    } else {
        memcpy(buf, pipe->buffer + pos, a);
        memcpy(buf + a, pipe->buffer, n - a);
    }
}

/* n bytes of the ring from pos, to or from user memory, in at most two runs.
 * Called with no lock held: user memory can fault, and a fault may sleep. */
static long ring_to_user(const pipe_t *pipe, uint32_t pos, uint8_t *dst, uint32_t n)
{
    uint32_t a = pipe->size - pos;
    if (a > n) a = n;
    if (fop_copy_to(dst, pipe->buffer + pos, a)) return -1;
    return n > a && fop_copy_to(dst + a, pipe->buffer, n - a) ? -1 : 0;
}

static long ring_from_user(pipe_t *pipe, uint32_t pos, const uint8_t *src, uint32_t n)
{
    uint32_t a = pipe->size - pos;
    if (a > n) a = n;
    if (fop_copy_from(pipe->buffer + pos, src, a)) return -1;
    return n > a && fop_copy_from(pipe->buffer, src + a, n - a) ? -1 : 0;
}

/* n bytes were copied out of the ring from tail: they leave it, and writers hear
 * of the room. A packet goes when its last byte does. Under rd_mutex. */
static void ring_taken(pipe_t *pipe, uint32_t n)
{
    uint64_t f = spin_lock_irq(&pipe->lock);
    int was_writable = pipe_writable(pipe);
    if (pipe->packet && pipe->pk_count) {
        if (n < pipe->pk_len[pipe->pk_tail]) pipe->pk_len[pipe->pk_tail] = (uint16_t)(pipe->pk_len[pipe->pk_tail] - n);
        else { pipe->pk_tail = (uint8_t)((pipe->pk_tail + 1) % PIPE_PKT_MAX); pipe->pk_count--; }
    }
    pipe->tail = (pipe->tail + n) & (pipe->size - 1);
    pipe->count -= n;
    /* the read that makes it writable again is the writer's edge */
    int now_writable = !was_writable && pipe_writable(pipe);
    if (now_writable) pipe->out_gen++;
    spin_unlock_irq(&pipe->lock, f);
    pipe_wake(&pipe->wr_wait);
    if (now_writable) pipe_notify(pipe);   /* an epoll/poll writer waits on poll_wq, not wr_wait */
}

/* n bytes were copied into the ring at head: they are the readers' now, in
 * packets of at most PIPE_BUF if the pipe has packets. Under wr_mutex. */
static void ring_given(pipe_t *pipe, uint32_t n)
{
    uint64_t f = spin_lock_irq(&pipe->lock);
    for (uint32_t left = pipe->packet ? n : 0, one; left; left -= one) {
        one = left < PIPE_BUF_SIZE ? left : PIPE_BUF_SIZE;
        pipe->pk_len[pipe->pk_head] = (uint16_t)one;
        pipe->pk_head = (uint8_t)((pipe->pk_head + 1) % PIPE_PKT_MAX);
        pipe->pk_count++;
    }
    pipe->head = (pipe->head + n) & (pipe->size - 1);
    pipe->count += n;
    pipe->in_gen++;
    vfs_file_t *async_rd = pipe->async_rd;
    spin_unlock_irq(&pipe->lock, f);
    pipe_wake(&pipe->rd_wait);
    pipe_notify(pipe);
    vfs_file_sigio(async_rd);
}

static void *pipe_buffer_alloc(pipe_t *pipe)
{
    int order = PIPE_DEF_ORDER;
    if (!capable_task(task_current(), CAP_SYS_RESOURCE))
        while (order > 0 && ((unsigned long)PAGE_SIZE << order) > pipe_max_size) order--;
    /* the user's pipe pages: past the hard limit nothing, past the soft 2 pages */
    pipe->acct_uid = task_current()->uid;
    unsigned long total = pipe_account(pipe->acct_uid, 1L << order);
    /* as Linux alloc_pipe_info: the soft limit cuts the pipe to 2 pages first,
     * then the hard limit is checked against what is left */
    if (pipe_user_unprivileged()) {
        if (pipe_user_pages_soft && total > pipe_user_pages_soft && order > 1) {
            total = pipe_account(pipe->acct_uid, 2 - (1L << order));
            order = 1;
        }
        if (pipe_user_pages_hard && total > pipe_user_pages_hard) {
            pipe_account(pipe->acct_uid, -(1L << order));
            return NULL;
        }
    }
    pipe->acct_pages = 1u << order;
    for (;; order = 0) {
        uint32_t size = (uint32_t)PAGE_SIZE << order;
        if (cgroup_charge_file(&pipe->cg, 0, size) == 0) {
            void *p = buddy_alloc(order);
            if (p) {
                pipe->size = size; pipe->order = order;
                if (pipe->acct_pages != (1u << order)) {   /* fell back to a smaller buffer */
                    pipe_account(pipe->acct_uid, (long)(1u << order) - (long)pipe->acct_pages);
                    pipe->acct_pages = 1u << order;
                }
                return p;
            }
            cgroup_file_release(pipe->cg, size);
            pipe->cg = NULL;   /* the release dropped the hold: the next try takes its own */
        }
        if (order == 0) { pipe_account(pipe->acct_uid, -(long)pipe->acct_pages); pipe->acct_pages = 0; return NULL; }
    }
}

static void pipe_buffer_undo(pipe_t *pipe)
{
    buddy_free(VIRT_TO_PHYS((uint64_t)pipe->buffer), pipe->order);
    cgroup_file_release(pipe->cg, pipe->size);
    if (pipe->acct_pages) pipe_account(pipe->acct_uid, -(long)pipe->acct_pages);
    pipe->acct_pages = 0;
}

/* Data goes straight between the ring and user memory, once each way (Linux
 * copies the same; a kernel bounce buffer made it twice, and 64 KB through a
 * pipe 1.3x Linux). The copy runs unlocked, since user memory can fault: the
 * reader takes the run [tail, tail+n) of what is in the pipe, the writer the
 * run [head, head+n) of what is free, and only pipe->lock moves tail, head and
 * count, after the copy. rd_mutex and wr_mutex keep it to one copy each way;
 * a reader or writer that must wait lets its mutex go, so an O_NONBLOCK one
 * behind it is not held up. F_SETPIPE_SZ takes both. A copy that faults
 * leaves the pipe as it was: no bytes are lost. */
static ssize_t pipe_read(vfs_file_t *file, void *buf, size_t len)
{
    pipe_t *pipe = file_pipe(file);
    uint8_t *p = (uint8_t *)buf;
    size_t read = 0;

    if (len == 0) return 0;
    if (mutex_lock_killable(&pipe->rd_mutex)) return -4;   /* EINTR */
    while (read < len) {
        uint64_t f = spin_lock_irq(&pipe->lock);
        uint32_t avail = pipe->count;
        if (avail == 0) {
            if (read > 0 || pipe->writers == 0) {
                spin_unlock_irq(&pipe->lock, f);
                break; /* short read or EOF */
            }
            if (file->flags & O_NONBLOCK) {
                spin_unlock_irq(&pipe->lock, f);
                mutex_unlock(&pipe->rd_mutex);
                return -11; /* EAGAIN */
            }
            if (task_has_actionable_signal()) {
                spin_unlock_irq(&pipe->lock, f);
                mutex_unlock(&pipe->rd_mutex);
                return -4; /* EINTR */
            }
            spin_unlock_irq(&pipe->lock, f);
            mutex_unlock(&pipe->rd_mutex);
            f = spin_lock_irq(&pipe->lock);
            if (pipe->count == 0 && pipe->writers != 0)
                sleep_on_locked(&pipe->rd_wait, &pipe->lock, f);
            else
                spin_unlock_irq(&pipe->lock, f);
            if (mutex_lock_killable(&pipe->rd_mutex)) return -4;
            continue;
        }
        uint32_t n = avail < (len - read) ? avail : (uint32_t)(len - read);
        uint32_t take = n;   /* bytes leaving the ring: a packet goes whole */
        int one_packet = pipe->packet && pipe->pk_count;
        if (one_packet) {
            take = pipe->pk_len[pipe->pk_tail];
            n = take < (len - read) ? take : (uint32_t)(len - read);
        }
        uint32_t pos = pipe->tail;
        spin_unlock_irq(&pipe->lock, f);

        if (ring_to_user(pipe, pos, p + read, n) != 0) {
            mutex_unlock(&pipe->rd_mutex);
            return read ? (ssize_t)read : -14; /* EFAULT */
        }
        ring_taken(pipe, take);
        read += n;
        if (one_packet) break;   /* a packet read returns that packet alone */
    }
    mutex_unlock(&pipe->rd_mutex);
    return (ssize_t)read;
}

static ssize_t pipe_write(vfs_file_t *file, const void *buf, size_t len)
{
    pipe_t *pipe = file_pipe(file);
    const uint8_t *p = (const uint8_t *)buf;
    size_t written = 0;

    if (len == 0) return 0;
    if (mutex_lock_killable(&pipe->wr_mutex)) return -4;   /* EINTR */
    while (written < len) {
        uint64_t f = spin_lock_irq(&pipe->lock);
        if (pipe->readers == 0) {
            spin_unlock_irq(&pipe->lock, f);
            mutex_unlock(&pipe->wr_mutex);
            task_signal(task_current(), SIGPIPE);
            return written ? (ssize_t)written : -32; /* EPIPE */
        }
        uint32_t free = pipe->size - pipe->count;
        /* POSIX: a write of up to PIPE_BUF goes in whole or waits, so writers
         * sharing a pipe never interleave inside one record. A packet pipe
         * takes each PIPE_BUF piece as a packet, which needs a packet slot too */
        uint32_t need = len <= PIPE_BUF_SIZE ? (uint32_t)(len - written) : 1;
        if (pipe->packet) {
            need = (len - written) < PIPE_BUF_SIZE ? (uint32_t)(len - written) : PIPE_BUF_SIZE;
            if (pipe->pk_count >= PIPE_PKT_MAX) free = 0;
        }
        if (free < need) {
            if (file->flags & O_NONBLOCK) {
                spin_unlock_irq(&pipe->lock, f);
                mutex_unlock(&pipe->wr_mutex);
                return written ? (ssize_t)written : -11; /* EAGAIN */
            }
            if (task_has_actionable_signal()) {
                spin_unlock_irq(&pipe->lock, f);
                mutex_unlock(&pipe->wr_mutex);
                return written ? (ssize_t)written : -4; /* EINTR */
            }
            spin_unlock_irq(&pipe->lock, f);
            mutex_unlock(&pipe->wr_mutex);
            f = spin_lock_irq(&pipe->lock);
            if (pipe->readers != 0 && pipe->size - pipe->count < need)
                sleep_on_locked(&pipe->wr_wait, &pipe->lock, f);
            else
                spin_unlock_irq(&pipe->lock, f);
            if (mutex_lock_killable(&pipe->wr_mutex)) return written ? (ssize_t)written : -4;
            continue;
        }
        uint32_t n = free < (len - written) ? free : (uint32_t)(len - written);
        if (pipe->packet) n = need;
        uint32_t pos = pipe->head;
        spin_unlock_irq(&pipe->lock, f);

        if (ring_from_user(pipe, pos, p + written, n) != 0) {
            mutex_unlock(&pipe->wr_mutex);
            return written ? (ssize_t)written : -14; /* EFAULT */
        }

        ring_given(pipe, n);
        written += n;
    }
    mutex_unlock(&pipe->wr_mutex);
    return (ssize_t)written;
}

/* The pipe's inode is the pipe's own (cached = 1): the last end frees it here.
 * So no end's file may reach it after this returns: the other end may be
 * closing on another CPU and free it the moment the lock drops. file->inode is
 * cleared before that, and fput / vfs_file_put, which run after ->close, see
 * no inode. (They read it after close: the last close freed the inode, its
 * memory went to someone else, and fput freed that: "kfree bad ptr", panic.) */
static int pipe_close(vfs_file_t *file)
{
    pipe_t *pipe = (pipe_t *)file->inode->priv;
    vfs_inode_t *inode = file->inode;
    file->inode = NULL;
    uint64_t f = spin_lock_irq(&pipe->lock);

    int acc = file->flags & 3;           /* O_RDWR: a reopened end counts as both */
    if (acc != O_WRONLY && pipe->readers > 0) { if (--pipe->readers == 0) pipe->out_gen++; }
    if (acc != O_RDONLY && pipe->writers > 0) { if (--pipe->writers == 0) pipe->in_gen++; }
    if (pipe->async_rd == file) pipe->async_rd = NULL;

    wake_up(&pipe->rd_wait);
    wake_up(&pipe->wr_wait);
    poll_notify();

    if (pipe->readers == 0 && pipe->writers == 0) {
        spin_unlock_irq(&pipe->lock, f);
        pipe_buffer_undo(pipe);
        kfree(pipe);
        kfree(inode);
    } else {
        spin_unlock_irq(&pipe->lock, f);
    }

    return 0;
}

static void pipe_poll_gens(vfs_file_t *file, uint64_t *in_gen, uint64_t *out_gen)
{
    pipe_t *pipe = file_pipe(file);
    if (!pipe) { *in_gen = *out_gen = 0; return; }
    if (!__atomic_load_n(&pipe->polled, __ATOMIC_ACQUIRE)) {   /* set under the lock: see pipe_notify */
        uint64_t f = spin_lock_irq(&pipe->lock);
        pipe->polled = 1;
        spin_unlock_irq(&pipe->lock, f);
    }
    *in_gen  = __atomic_load_n(&pipe->in_gen, __ATOMIC_RELAXED);
    *out_gen = __atomic_load_n(&pipe->out_gen, __ATOMIC_RELAXED);
}

static int pipe_poll(vfs_file_t *file)
{
    pipe_t *pipe = file_pipe(file);
    uint64_t f = spin_lock_irq(&pipe->lock);
    pipe->polled = 1;   /* pipe_notify: from now on its changes reach poll_wq */
    uint32_t avail = pipe->count;
    uint32_t free  = pipe->size - avail;
    spin_unlock_irq(&pipe->lock, f);
    int acc = file->flags & 3;
    int r = 0;
    if (acc != O_WRONLY) {
        if (avail > 0) r |= 0x0001; /* POLLIN  */
        /* no writer: POLLHUP, and POLLIN only while data is left, as Linux's
         * pipe_poll (LTP poll03). poll and epoll report POLLHUP unasked and
         * select counts it readable, so a reader still sees its EOF. */
        if (pipe->writers == 0) r |= 0x0010;
    }
    if (acc != O_RDONLY) {
        /* writable with a page free, as Linux's page-sized slots give (and
         * POSIX's PIPE_BUF): a half-read full pipe is not writable yet */
        if (free >= PIPE_BUF_SIZE || free == pipe->size) r |= 0x0004; /* POLLOUT, as pipe_writable */
        if (pipe->readers == 0) r |= 0x0008; /* POLLERR: write end with no reader */
    }
    return r;
}

#define FIONREAD 0x541B

static int pipe_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
    if (cmd != FIONREAD) return -ENOTTY;
    pipe_t *pipe = file_pipe(file);
    uint64_t f = spin_lock_irq(&pipe->lock);
    int avail = (int)pipe->count;
    spin_unlock_irq(&pipe->lock, f);
    return copy_to_user((void *)(uintptr_t)arg, &avail, sizeof(avail)) ? -14 : 0;
}

static vfs_fops_t pipe_fops;
/* open("/proc/self/fd/N") of a pipe end: one more reader, writer or both, as
 * on Linux (bash's <(...) hands out /dev/fd/63). The pipe is open already, so
 * nothing waits; pipe_close takes the count back. */
static int pipe_open_again(vfs_inode_t *in, vfs_file_t *file, int flags)
{
    pipe_t *pipe = (pipe_t *)in->priv;
    int acc = flags & 3;
    uint64_t f = spin_lock_irq(&pipe->lock);
    if (pipe->readers == 0 && pipe->writers == 0) { spin_unlock_irq(&pipe->lock, f); return -ENXIO; }
    if (acc != O_WRONLY) pipe->readers++;
    if (acc != O_RDONLY) pipe->writers++;
    spin_unlock_irq(&pipe->lock, f);
    (void)file;
    return 0;
}

/* an anonymous pipe: its inode is its own and goes with its last end */
int vfs_is_anon_pipe(const vfs_inode_t *in) { return in && in->fops == &pipe_fops; }

static vfs_fops_t pipe_fops = {
    .poll_keyed = 1,
    .takes_async = 1,
    .open  = pipe_open_again,
    .read  = pipe_read,
    .write = pipe_write,
    .close = pipe_close,
    .poll  = pipe_poll,
    .poll_gens = pipe_poll_gens,
    .ioctl = pipe_ioctl,
};

/* ── named pipes (FIFO) — mknod S_IFIFO + open rendezvous ──────────
 * A FIFO has a pipe_t while a file is open on it, and the file points at it
 * (f->priv): the last close drops it and what nobody read, as POSIX and Linux
 * have it. It is found by filesystem, inode number and generation, since a
 * filesystem may hand out several vfs_inodes for one file (ext2: one per name)
 * and give the number of a removed one, still open, to another. The pipe hung
 * on the inode for as long as that lived: a writer coming back to a FIFO left
 * unread found it full and slept for good (LTP gf12), and two links of a FIFO
 * on ext2 never met. It reuses pipe_read/write/poll. open() blocks until both a
 * reader and a writer are present (Linux FIFO semantics), unless O_NONBLOCK. */
#define FIFO_HASH 64
static spinlock_t fifo_glock = SPINLOCK_INIT;
static pipe_t    *fifo_hash[FIFO_HASH];

static pipe_t **fifo_slot(const void *sb, uint64_t ino)
{
    return &fifo_hash[(ino ^ ((uintptr_t)sb >> 6)) % FIFO_HASH];
}

/* The pipe of the FIFO in, one more file on it; made if none is open. NULL: no memory. */
static pipe_t *fifo_get(vfs_inode_t *in)
{
    pipe_t **slot = fifo_slot(in->i_sb, in->ino), *made = NULL, *pipe;
    vfs_stat_t st;
    uint32_t gen = vfs_inode_getattr(in, &st) ? 0 : st.generation;
    for (;;) {
        uint64_t g = spin_lock_irq(&fifo_glock);
        for (pipe = *slot; pipe; pipe = pipe->fifo_next)
            if (pipe->fifo_sb == in->i_sb && pipe->fifo_ino == in->ino && pipe->fifo_gen == gen) break;
        if (!pipe && made) {
            pipe = made;
            made = NULL;
            pipe->fifo_next = *slot;
            *slot = pipe;
        }
        if (pipe) pipe->fifo_files++;
        spin_unlock_irq(&fifo_glock, g);
        if (pipe || made) break;
        made = kmalloc(sizeof(*made));
        if (!made) return NULL;
        memset(made, 0, sizeof(*made));
        uint64_t bp = (uint64_t)pipe_buffer_alloc(made);
        if (!bp) { kfree(made); return NULL; }
        made->buffer = (uint8_t *)PHYS_TO_VIRT(bp);
        made->lock = (spinlock_t)SPINLOCK_INIT;
        made->rd_mutex = (mutex_t)MUTEX_INIT;
        made->wr_mutex = (mutex_t)MUTEX_INIT;
        wait_queue_init(&made->rd_wait);
        wait_queue_init(&made->wr_wait);
        wait_queue_init(&made->open_wait);
        made->fifo_sb  = in->i_sb;
        made->fifo_ino = in->ino;
        made->fifo_gen = gen;
    }
    if (made) {   /* another opener was first */
        pipe_buffer_undo(made);
        kfree(made);
    }
    return pipe;
}

/* One file fewer; the last one takes the pipe along. */
static void fifo_put(pipe_t *pipe)
{
    uint64_t g = spin_lock_irq(&fifo_glock);
    int last = --pipe->fifo_files == 0;
    for (pipe_t **pp = fifo_slot(pipe->fifo_sb, pipe->fifo_ino); last && *pp; pp = (pipe_t **)&(*pp)->fifo_next)
        if (*pp == pipe) { *pp = pipe->fifo_next; break; }
    spin_unlock_irq(&fifo_glock, g);
    if (!last) return;
    pipe_buffer_undo(pipe);
    kfree(pipe);
}

/* Give up an open that waited for the other end */
static int fifo_open_fail(vfs_file_t *file, uint32_t *end, uint64_t f, int err)
{
    pipe_t *pipe = file->priv;
    (*end)--;
    spin_unlock_irq(&pipe->lock, f);
    file->priv = NULL;
    fifo_put(pipe);
    return err;
}

static int fifo_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
    pipe_t *pipe = fifo_get(inode);
    if (!pipe) return -ENOMEM;
    file->priv = pipe;

    int acc = flags & 3;   /* O_RDONLY=0 O_WRONLY=1 O_RDWR=2 */
    uint64_t f = spin_lock_irq(&pipe->lock);
    if (acc != O_WRONLY) { pipe->readers++; pipe->r_opens++; }
    if (acc != O_RDONLY) { pipe->writers++; pipe->w_opens++; }
    uint32_t r_seen = pipe->r_opens, w_seen = pipe->w_opens;
    /* the other end already open now: no wait. (Counting only opens after this
     * one missed a writer that opened first, was woken by this open, wrote and
     * closed before this reader looked again: the reader slept for good.) */
    int peer = acc == O_RDONLY ? pipe->writers > 0 : acc == O_WRONLY ? pipe->readers > 0 : 1;
    wake_up(&pipe->open_wait);
    spin_unlock_irq(&pipe->lock, f);
    if (peer) return 0;

    /* Wait for the other end to have opened, not to be open now: a writer that
     * opened, wrote and closed before this reader ran still ends the wait. */
    if (acc == O_RDONLY) {
        for (;;) {
            f = spin_lock_irq(&pipe->lock);
            if (pipe->writers > 0 || pipe->w_opens != w_seen || (file->flags & O_NONBLOCK)) { spin_unlock_irq(&pipe->lock, f); break; }
            if (task_has_actionable_signal()) return fifo_open_fail(file, &pipe->readers, f, -EINTR);
            sleep_on_locked(&pipe->open_wait, &pipe->lock, f);
        }
    } else if (acc == O_WRONLY) {
        for (;;) {
            f = spin_lock_irq(&pipe->lock);
            if (pipe->readers > 0 || pipe->r_opens != r_seen) { spin_unlock_irq(&pipe->lock, f); break; }
            if (file->flags & O_NONBLOCK) return fifo_open_fail(file, &pipe->writers, f, -ENXIO);
            if (task_has_actionable_signal()) return fifo_open_fail(file, &pipe->writers, f, -EINTR);
            sleep_on_locked(&pipe->open_wait, &pipe->lock, f);
        }
    }
    return 0;
}

static int fifo_close(vfs_file_t *file)
{
    pipe_t *pipe = file->priv;
    if (!pipe) return 0;
    file->priv = NULL;
    uint64_t f = spin_lock_irq(&pipe->lock);
    int acc = file->flags & 3;
    if (acc != O_WRONLY && pipe->readers > 0 && --pipe->readers == 0) pipe->out_gen++;
    if (pipe->async_rd == file) pipe->async_rd = NULL;
    if (acc != O_RDONLY && pipe->writers > 0 && --pipe->writers == 0) pipe->in_gen++;
    wake_up(&pipe->rd_wait);
    wake_up(&pipe->wr_wait);
    wake_up(&pipe->open_wait);
    spin_unlock_irq(&pipe->lock, f);
    poll_notify();
    fifo_put(pipe);
    return 0;
}

static vfs_fops_t fifo_fops = {
    .poll_keyed = 1,
    .takes_async = 1,
    .open  = fifo_open,
    .read  = pipe_read,
    .write = pipe_write,
    .close = fifo_close,
    .poll  = pipe_poll,
    .poll_gens = pipe_poll_gens,
    .ioctl = pipe_ioctl,
};

void fifo_init_inode(vfs_inode_t *in)
{
    in->fops = &fifo_fops;
    in->priv = NULL;   /* the pipe is its open files' */
}

int vfs_pipe(int pipefd[2], int flags)
{
    pipe_t *pipe = kmalloc(sizeof(*pipe));
    if (!pipe) return -1;
    memset(pipe, 0, sizeof(*pipe));
    uint64_t buf_phys = (uint64_t)pipe_buffer_alloc(pipe);
    if (!buf_phys) { kfree(pipe); return -ENFILE; }   /* as Linux: no pipe, ENFILE (the hard limit too) */
    pipe->buffer = (uint8_t *)PHYS_TO_VIRT(buf_phys);
    pipe->readers = 1;
    pipe->writers = 1;
    pipe->packet = (flags & O_DIRECT) != 0;
    pipe->lock = (spinlock_t)SPINLOCK_INIT;
    pipe->rd_mutex = (mutex_t)MUTEX_INIT;
    pipe->wr_mutex = (mutex_t)MUTEX_INIT;
    wait_queue_init(&pipe->rd_wait);
    wait_queue_init(&pipe->wr_wait);

    vfs_inode_t *inode = kmalloc(sizeof(*inode));
    if (!inode) {
        pipe_buffer_undo(pipe);
        kfree(pipe);
        return -1;
    }
    memset(inode, 0, sizeof(*inode));
    static volatile uint32_t pipe_ino;   /* pipefs: each pipe its own, as fstat and /proc/<pid>/fd show */
    inode->ino    = 0x60000000ULL + atomic_fetch_add32(&pipe_ino, 1);
    inode->mode   = S_IFIFO | 0600;   /* its maker's, as Linux: who else opens fd/N of it needs the right */
    inode->uid    = task_fsuid(task_current());
    inode->gid    = task_fsgid(task_current());
    inode->fops   = &pipe_fops;
    inode->priv   = pipe;
    inode->refcount = 2;
    inode->cached = 1; /* pipe_close handles inode lifetime internally */

    vfs_file_t *rf = kmalloc(sizeof(*rf));
    vfs_file_t *wf = kmalloc(sizeof(*wf));
    if (!rf || !wf) {
        kfree(rf);
        kfree(wf);
        pipe_buffer_undo(pipe);
        kfree(pipe);
        kfree(inode);
        return -1;
    }

    memset(rf, 0, sizeof(*rf));
    rf->inode = inode;
    rf->flags = O_RDONLY | (flags & O_NONBLOCK);
    rf->refcount = 0;

    memset(wf, 0, sizeof(*wf));
    wf->inode = inode;
    /* O_DIRECT, a packet pipe (Linux 3.4): only the write end carries the flag, as
     * in Linux's create_pipe_files (F_GETFL shows it there, not on the read end) */
    wf->flags = O_WRONLY | (flags & (O_NONBLOCK | O_DIRECT));
    wf->refcount = 0;

    /* Both ends in the table or neither. The results were not looked at: past
     * RLIMIT_NOFILE pipe() said 0 with -EMFILE for an fd, and the pipe, its
     * buffer, inode and files were never freed, so a process at its limit
     * calling pipe() in a loop ate kernel memory until the machine had none. */
    process_t *p = task_current();
    int r0 = fd_alloc_from(p->fds, rf, 0, flags & O_CLOEXEC);
    if (r0 < 0) {
        pipe_buffer_undo(pipe);
        kfree(pipe);
        kfree(inode);
        kfree(rf);
        kfree(wf);
        return r0;
    }
    int r1 = fd_alloc_from(p->fds, wf, 0, flags & O_CLOEXEC);
    if (r1 < 0) {
        /* the read end is in the table: take it back and let it go as any close
         * would (fput: pipe_close drops the reader); the write end never was in
         * it, so its close is called directly, and the pipe goes with it */
        vfs_file_t *x = fd_remove(p->fds, r0);
        if (x == rf) fput(x);
        else if (x) fd_alloc_at(p->fds, x, r0);   /* not ours any more: put it back */
        pipe_close(wf);
        kfree(wf);
        return r1;
    }
    pipefd[0] = r0;
    pipefd[1] = r1;
    return 0;
}

void *pipe_of(vfs_file_t *file)
{
    if (!file || !file->inode || (file->inode->fops != &pipe_fops && file->inode->fops != &fifo_fops))
        return NULL;
    return file_pipe(file);
}

/* tee(2): up to len bytes from the front of the pipe into kbuf, left in it.
 * Waits for data as a read does unless nonblock (SPLICE_F_NONBLOCK or the end's
 * O_NONBLOCK); 0 when it is empty with no writer left. */
ssize_t pipe_peek(vfs_file_t *file, void *kbuf, size_t len, int nonblock)
{
    pipe_t *pipe = pipe_of(file);
    if (!pipe) return -EINVAL;
    if (!len) return 0;
    if (mutex_lock_killable(&pipe->rd_mutex)) return -EINTR;
    for (;;) {
        uint64_t f = spin_lock_irq(&pipe->lock);
        if (pipe->count) {
            uint32_t n = pipe->count < len ? pipe->count : (uint32_t)len;
            ring_copy(pipe, pipe->tail, kbuf, n, 0);   /* a look, not a read */
            spin_unlock_irq(&pipe->lock, f);
            mutex_unlock(&pipe->rd_mutex);
            return n;
        }
        int stop = pipe->writers == 0 ? 0 : nonblock || (file->flags & O_NONBLOCK) ? -EAGAIN :
                   task_has_actionable_signal() ? -EINTR : 1;
        if (stop <= 0) { spin_unlock_irq(&pipe->lock, f); mutex_unlock(&pipe->rd_mutex); return stop; }
        mutex_unlock(&pipe->rd_mutex);
        sleep_on_locked(&pipe->rd_wait, &pipe->lock, f);
        if (mutex_lock_killable(&pipe->rd_mutex)) return -EINTR;
    }
}

/* What a splice of len finds: the room to fill, a page at least, as for poll, or
 * all of len (a pipe of packets has a page for each packet it may still take);
 * or the bytes to take, of packets the first. */
static uint32_t splice_finds(const pipe_t *pipe, int write, size_t len)
{
    uint32_t n = pipe->count;
    if (write) {
        uint32_t slots = pipe->packet ? (uint32_t)(PIPE_PKT_MAX - pipe->pk_count) * PIPE_BUF_SIZE : ~0U;
        n = pipe->size - pipe->count;
        if (n > slots) n = slots;
        if (n < PIPE_BUF_SIZE && n < len) return 0;
    } else if (pipe->packet && pipe->pk_count) {
        n = pipe->pk_len[pipe->pk_tail];
    }
    return n < len ? n : (uint32_t)len;
}

/* splice(2) goes straight from the ring to another file, or from one into the
 * ring. pipe_hold waits for bytes (write: for room) unless nonblock or the end
 * is O_NONBLOCK, and keeps other readers (writers) out until pipe_release.
 * *run is where the bytes are (where to put them), kernel memory; how many
 * comes back, at most len. They end where the ring wraps around, unless they
 * are to be whole: a message cannot go in two pieces. 0: no byte and no writer.
 * n of them leave the pipe (are its new ones) with pipe_release; the others
 * stay as they were, so what the other file did not take is not lost. */
ssize_t pipe_hold(vfs_file_t *end, int write, size_t len, int nonblock, int whole, uint8_t **run)
{
    pipe_t *pipe = pipe_of(end);
    mutex_t *m = write ? &pipe->wr_mutex : &pipe->rd_mutex;
    wait_queue_t *q = write ? &pipe->wr_wait : &pipe->rd_wait;
    uint32_t n, pos;
    for (;;) {
        if (mutex_lock_killable(m)) return -EINTR;
        uint64_t f = spin_lock_irq(&pipe->lock);
        /* nobody copies out of an empty ring: from its start it is one piece */
        if (write && !pipe->count) pipe->head = pipe->tail = 0;
        n = splice_finds(pipe, write, len);
        pos = write ? pipe->head : pipe->tail;
        int alone = write ? !pipe->readers : !n && !pipe->writers;   /* nobody at the other end */
        spin_unlock_irq(&pipe->lock, f);
        if (n && !alone) break;
        mutex_unlock(m);
        if (alone && write) task_signal(task_current(), SIGPIPE);
        if (alone) return write ? -EPIPE : 0;
        if (nonblock || (end->flags & O_NONBLOCK)) return -EAGAIN;
        if (task_has_actionable_signal()) return -EINTR;
        f = spin_lock_irq(&pipe->lock);
        if (!splice_finds(pipe, write, len) && (write ? pipe->readers : pipe->writers)) sleep_on_locked(q, &pipe->lock, f);
        else spin_unlock_irq(&pipe->lock, f);
    }
    uint32_t straight = pipe->size - pos;
    *run = pipe->buffer + pos;
    if (n <= straight) return n;
    if (!whole) return straight;
    *run = kmalloc_buf(n);
    if (!*run) { mutex_unlock(m); return -ENOMEM; }
    if (!write) ring_copy(pipe, pos, *run, n, 0);
    return n;
}

void pipe_release(vfs_file_t *end, int write, uint8_t *run, size_t n)
{
    pipe_t *pipe = pipe_of(end);
    int own = run < pipe->buffer || run >= pipe->buffer + pipe->size;   /* not the ring: from kmalloc_buf */
    if (n && write && own) ring_copy(pipe, pipe->head, run, (uint32_t)n, 1);
    if (n && write) ring_given(pipe, (uint32_t)n);
    else if (n)     ring_taken(pipe, (uint32_t)n);
    mutex_unlock(write ? &pipe->wr_mutex : &pipe->rd_mutex);
    if (own) kfree(run);
}

/* F_GETPIPE_SZ and F_SETPIPE_SZ. A size becomes a power-of-two number of pages;
 * the data in the pipe moves over, and must fit (EBUSY). -EBADF: not a pipe. */
long pipe_fcntl_size(vfs_file_t *file, int set, unsigned long arg)
{
    pipe_t *pipe = pipe_of(file);
    if (!pipe) return -EBADF;
    if (!set) return pipe->size;
    if (arg > (1UL << 31)) return -EINVAL;
    uint32_t size = PAGE_SIZE;
    int order = 0;
    while (size < arg) { size <<= 1; order++; }
    if (size == pipe->size) return size;
    if (size > pipe_max_size && size > pipe->size && !capable_task(task_current(), CAP_SYS_RESOURCE))
        return -EPERM;
    if (order >= BUDDY_MAX_ORDER) return -ENOMEM;
    /* the user's pipe pages may not pass either limit by growing (EPERM, Linux) */
    long grow = (long)(1u << order) - (long)pipe->acct_pages;
    if (grow > 0) {
        unsigned long total = pipe_account(pipe->acct_uid, grow);
        if (pipe_user_unprivileged() &&
            ((pipe_user_pages_hard && total > pipe_user_pages_hard) ||
             (pipe_user_pages_soft && total > pipe_user_pages_soft))) {
            pipe_account(pipe->acct_uid, -grow);
            return -EPERM;
        }
    }
    /* The new buffer is charged to the pipe's owner with a hold of its own, which
     * the old buffer's release then gives back. cgroup_charge_file took no hold
     * when the caller's cgroup was the owner, and the release always drops one:
     * each resize cost the owner a reference, until a cgroup still in use was
     * parked and reused (an unprivileged loop of resized pipes reset Casper; in
     * the test boots the root cgroup holds too many references to reach 0). */
    void *oldcg = pipe->cg, *cg = oldcg;
    if (oldcg ? cgroup_charge_to(oldcg, size, 0) : cgroup_charge_file(&cg, 0, size)) {
        if (grow > 0) pipe_account(pipe->acct_uid, -grow);
        return -ENOMEM;
    }
    void *phys = buddy_alloc(order);
    if (!phys) { cgroup_file_release(cg, size); if (grow > 0) pipe_account(pipe->acct_uid, -grow); return -ENOMEM; }
    uint8_t *nb = (uint8_t *)PHYS_TO_VIRT((uint64_t)phys);

    /* no copy may be running in the old ring (see pipe_read) */
    mutex_lock(&pipe->wr_mutex);
    mutex_lock(&pipe->rd_mutex);
    uint64_t f = spin_lock_irq(&pipe->lock);
    if (pipe->count > size) {
        spin_unlock_irq(&pipe->lock, f);
        mutex_unlock(&pipe->rd_mutex);
        mutex_unlock(&pipe->wr_mutex);
        buddy_free((uint64_t)phys, order);
        cgroup_file_release(cg, size);
        if (grow > 0) pipe_account(pipe->acct_uid, -grow);
        return -EBUSY;
    }
    ring_copy(pipe, pipe->tail, nb, pipe->count, 0);
    uint8_t *old = pipe->buffer;
    int old_order = pipe->order;
    uint32_t old_size = pipe->size;
    pipe->buffer = nb;
    pipe->size   = size;
    pipe->order  = order;
    pipe->tail   = 0;
    pipe->head   = pipe->count % size;
    pipe->out_gen++;
    wake_up(&pipe->wr_wait);
    spin_unlock_irq(&pipe->lock, f);
    mutex_unlock(&pipe->rd_mutex);
    mutex_unlock(&pipe->wr_mutex);
    pipe->cg = cg;
    buddy_free(VIRT_TO_PHYS((uint64_t)old), old_order);
    cgroup_file_release(oldcg, old_size);   /* no owner: nothing was charged for it */
    if (grow < 0) pipe_account(pipe->acct_uid, grow);
    pipe->acct_pages = 1u << order;
    poll_notify_key(pipe);
    return size;
}

/* F_SETFL changed O_ASYNC on a pipe end: its read end is told of new data */
void pipe_fcntl_async(vfs_file_t *file)
{
    pipe_t *pipe = pipe_of(file);
    if (!pipe || (file->flags & 3) == O_WRONLY) return;
    uint64_t f = spin_lock_irq(&pipe->lock);
    if (file->flags & O_ASYNC) pipe->async_rd = file;
    else if (pipe->async_rd == file)        pipe->async_rd = NULL;
    spin_unlock_irq(&pipe->lock, f);
}
