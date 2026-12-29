/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── eventfd ─────────────────────────────────────────────── */

#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK  O_NONBLOCK
#define EFD_CLOEXEC   O_CLOEXEC

/* All of it is under src.lock, the lock of its own wait list: a write with nobody
 * waiting is one locked instruction and its data */
typedef struct {
    struct poll_src src;
    uint64_t   count;
    int        flags;
    uint32_t   id;           /* stable number shown as fdinfo's eventfd-id */
    eventfd_hook_t *hooks;   /* kernel listeners (eventfd_hook_add) */
} eventfd_t;

#define EFD_FULL ((uint64_t)-2)   /* the most it counts to */

static uint32_t eventfd_next_id;   /* last eventfd-id handed out */

/* the count went up: kernel listeners first; one that takes it empties it.
 * Caller holds src.lock. */
static void eventfd_run_hooks(eventfd_t *efd)
{
    int take = 0;
    for (eventfd_hook_t *h = efd->hooks; h; h = h->next) take |= h->fn(h->arg);
    if (take) efd->count = 0;
}

/* Take the count, or one of it from a semaphore: 0 if there is nothing */
static int eventfd_take(eventfd_t *efd, uint64_t *val)
{
    uint64_t f = spin_lock_irq(&efd->src.lock);
    *val = efd->count && (efd->flags & EFD_SEMAPHORE) ? 1 : efd->count;
    efd->count -= *val;
    if (*val) poll_src_unlock_wake(&efd->src, POLLOUT_SET, 1, f);
    else spin_unlock_irq(&efd->src.lock, f);
    return *val != 0;
}

/* Add val if there is room for it. Each write is told, also one to a count that was
 * not 0 (an EPOLLET watcher hears of every one, as on Linux), and lets as many blocked
 * readers go as it is enough for. */
static int eventfd_give(eventfd_t *efd, uint64_t val)
{
    uint64_t f = spin_lock_irq(&efd->src.lock);
    if (EFD_FULL - efd->count < val) {
        spin_unlock_irq(&efd->src.lock, f);
        return 0;
    }
    efd->count += val;
    if (val) eventfd_run_hooks(efd);
    int readers = !(efd->flags & EFD_SEMAPHORE) ? 1 : val < 0x7fffffff ? (int)val : 0x7fffffff;
    poll_src_unlock_wake(&efd->src, POLLIN_SET, readers, f);
    return 1;
}

static ssize_t eventfd_read_vfs(vfs_file_t *file, void *buf, size_t len)
{
    if (len < 8) return -EINVAL;
    eventfd_t *efd = (eventfd_t *)file->inode->priv;
    uint64_t val;
    if (file->flags & O_NONBLOCK) {
        if (!eventfd_take(efd, &val)) return -EAGAIN;
    } else {
        long r = poll_src_wait_one(&efd->src, POLLIN, eventfd_take(efd, &val), POLL_FOREVER);
        if (r) return r;
    }
    return fop_copy_to(buf, &val, 8) ? -EFAULT : 8;
}

static ssize_t eventfd_write_vfs(vfs_file_t *file, const void *buf, size_t len)
{
    if (len < 8) return -EINVAL;
    eventfd_t *efd = (eventfd_t *)file->inode->priv;
    uint64_t val = 0;
    if (fop_copy_from(&val, buf, 8) != 0) return -EFAULT;
    if (val == (uint64_t)-1) return -EINVAL;
    if (file->flags & O_NONBLOCK) return eventfd_give(efd, val) ? 8 : -EAGAIN;
    long r = poll_src_wait(&efd->src, POLLOUT, eventfd_give(efd, val), POLL_FOREVER);
    return r ? r : 8;
}

static int eventfd_poll_vfs(vfs_file_t *file)
{
    eventfd_t *efd = (eventfd_t *)file->inode->priv;
    uint64_t f = spin_lock_irq(&efd->src.lock);
    uint64_t cnt = efd->count;
    spin_unlock_irq(&efd->src.lock, f);
    /* EPOLLERR past the most a write can bring it to: only the kernel's own signals do */
    return (cnt ? POLLIN : 0) | (cnt < EFD_FULL ? POLLOUT : 0) | (cnt > EFD_FULL ? POLLERR : 0);
}

static struct poll_src *eventfd_poll_src(vfs_file_t *file) { return &((eventfd_t *)file->inode->priv)->src; }

static int eventfd_close_vfs(vfs_file_t *file)
{
    eventfd_t   *efd = (eventfd_t *)file->inode->priv;
    kfree(efd);
    file->inode->priv = NULL;   /* vfs_close frees the inode (avoid double free) */
    return 0;
}

static vfs_fops_t eventfd_fops = {
    .anon_name = "[eventfd]",
    .read  = eventfd_read_vfs,
    .write = eventfd_write_vfs,
    .poll  = eventfd_poll_vfs,
    .poll_src = eventfd_poll_src,
    .close = eventfd_close_vfs,
};

int eventfd_is(vfs_file_t *f)
{
    return f && f->inode && f->inode->fops == &eventfd_fops;
}

/* /proc/<pid>/fdinfo tail, as Linux's eventfd_show_fdinfo. Returns the bytes
 * written (no NUL), 0 for a non-eventfd or when it does not fit. */
int eventfd_fdinfo(vfs_file_t *f, char *buf, size_t sz)
{
    if (!eventfd_is(f)) return 0;
    eventfd_t *efd = (eventfd_t *)f->inode->priv;
    uint64_t fl = spin_lock_irq(&efd->src.lock);   /* count and flags as one snapshot */
    uint64_t cnt = efd->count;
    int sem = (efd->flags & EFD_SEMAPHORE) != 0;
    spin_unlock_irq(&efd->src.lock, fl);

    char num[24];
    int nd = 0;
    do { num[nd++] = "0123456789abcdef"[cnt & 15]; cnt >>= 4; } while (cnt);

    char dec[12];
    int dd = 0;
    uint32_t id = efd->id;
    do { dec[dd++] = (char)('0' + id % 10); id /= 10; } while (id);

    static const char k1[] = "eventfd-count: ";
    static const char k2[] = "\neventfd-id: ";
    static const char k3[] = "\neventfd-semaphore: ";
    size_t need = (sizeof(k1) - 1) + (nd < 16 ? 16 : (size_t)nd) + (sizeof(k2) - 1)
                + (size_t)dd + (sizeof(k3) - 1) + 2;
    if (need > sz) return 0;

    size_t n = 0;
    memcpy(buf + n, k1, sizeof(k1) - 1); n += sizeof(k1) - 1;
    for (int i = nd; i < 16; i++) buf[n++] = ' ';   /* %16llx padding */
    while (nd) buf[n++] = num[--nd];
    memcpy(buf + n, k2, sizeof(k2) - 1); n += sizeof(k2) - 1;
    while (dd) buf[n++] = dec[--dd];
    memcpy(buf + n, k3, sizeof(k3) - 1); n += sizeof(k3) - 1;
    buf[n++] = sem ? '1' : '0';
    buf[n++] = '\n';
    return (int)n;
}

void eventfd_signal_file(vfs_file_t *f, uint64_t n)
{
    eventfd_give((eventfd_t *)f->inode->priv, n);
}

int eventfd_hook_add(vfs_file_t *f, eventfd_hook_t *h)
{
    if (!eventfd_is(f)) return -EINVAL;
    eventfd_t *efd = (eventfd_t *)f->inode->priv;
    uint64_t fl = spin_lock_irq(&efd->src.lock);
    h->next = efd->hooks;
    efd->hooks = h;
    if (efd->count && h->fn(h->arg)) efd->count = 0;
    spin_unlock_irq(&efd->src.lock, fl);
    return 0;
}

void eventfd_hook_del(vfs_file_t *f, eventfd_hook_t *h)
{
    eventfd_t *efd = (eventfd_t *)f->inode->priv;
    uint64_t fl = spin_lock_irq(&efd->src.lock);
    for (eventfd_hook_t **p = &efd->hooks; *p; p = &(*p)->next)
        if (*p == h) { *p = h->next; break; }
    spin_unlock_irq(&efd->src.lock, fl);
}

static long sys_eventfd2(unsigned int initval, int flags)
{
    if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    eventfd_t *efd = kmalloc(sizeof(*efd));
    if (!efd) return -ENOMEM;
    efd->count = initval;
    efd->flags = flags;
    efd->id    = __atomic_add_fetch(&eventfd_next_id, 1, __ATOMIC_RELAXED);
    efd->hooks = NULL;
    poll_src_init(&efd->src);

    vfs_inode_t *in = kmalloc(sizeof(*in));
    if (!in) { kfree(efd); return -ENOMEM; }
    memset(in, 0, sizeof(*in));
    in->fops     = &eventfd_fops;
    in->priv     = efd;
    in->refcount = 1;

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { kfree(in); kfree(efd); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    f->flags    = anon_file_flags(flags);

    int fd = fd_alloc_own(f, in, flags & EFD_CLOEXEC);
    if (fd < 0) { kfree(f); kfree(in); kfree(efd); }
    return fd;
}

/* ── timerfd ─────────────────────────────────────────────── */

typedef struct {
    struct poll_src src;     /* who reads or polls it */
    int        clockid;
    int        flags;
    struct timeq_node due;   /* its next expiry (CLOCK_MONOTONIC ns), in timerfd_q while armed and not parked */
    uint64_t   interval_ns;  /* 0 = one-shot */
    uint64_t   expirations;  /* not yet read */
    uint8_t    parked;       /* due again while the last was unread: goes on when that is read */
} timerfd_t;                 /* all of it under timerfd_lock; poll goes without */

static struct timeq timerfd_q;
static spinlock_t   timerfd_lock = SPINLOCK_INIT;

/* From the timer service thread (kernel/sys/syscall_timer.c): count the due
 * expirations, wake readers and pollers, and say when the next one is due. The
 * lock is held for one at a time; close takes it out under it, then frees it. */
uint64_t timerfd_run_due(uint64_t now, struct timer_turn *turn)
{
    for (;; timer_turn_more(turn)) {
        uint64_t f = spin_lock_irq(&timerfd_lock);
        struct timeq_node *n = timeq_due(&timerfd_q, now);
        if (!n) {
            uint64_t next = timeq_next(&timerfd_q);
            spin_unlock_irq(&timerfd_lock, f);
            return next;
        }
        timerfd_t *t = avl_entry(n, timerfd_t, due);
        if (t->expirations) {
            t->parked = 1;
            timeq_del(&timerfd_q, n);
        } else {
            uint64_t times = 1;
            if (t->interval_ns) {   /* every period gone by counts, as Linux */
                times += (now - n->at) / t->interval_ns;
                timeq_set(&timerfd_q, n, n->at + times * t->interval_ns);
            } else {
                timeq_del(&timerfd_q, n);
            }
            __atomic_store_n(&t->expirations, times, __ATOMIC_SEQ_CST);
            poll_src_wake(&t->src, POLLIN);
        }
        spin_unlock_irq(&timerfd_lock, f);
    }
}

/* A parked one goes on: the periods gone by since count too. Its next expiry, for
 * ptimer_service_by; ~0 when it was not parked. timerfd_lock held. */
static uint64_t timerfd_go_on(timerfd_t *t, uint64_t now)
{
    if (!t->parked) return ~0ULL;
    uint64_t times = now > t->due.at ? (now - t->due.at) / t->interval_ns + 1 : 0;
    t->parked = 0;
    t->expirations += times;
    timeq_set(&timerfd_q, &t->due, t->due.at + times * t->interval_ns);
    return t->due.at;
}

/* Take the expirations nobody read yet: 0 if there are none */
static int timerfd_take(timerfd_t *t, uint64_t *val)
{
    uint64_t f = spin_lock_irq(&timerfd_lock);
    uint64_t at = t->expirations ? timerfd_go_on(t, mono_ns()) : ~0ULL;
    *val = t->expirations;
    t->expirations = 0;
    spin_unlock_irq(&timerfd_lock, f);
    if (at != ~0ULL) ptimer_service_by(at);
    return *val != 0;
}

static ssize_t timerfd_read_vfs(vfs_file_t *file, void *buf, size_t len)
{
    if (len < 8) return -EINVAL;
    timerfd_t *t = (timerfd_t *)file->inode->priv;
    uint64_t val;
    if (file->flags & O_NONBLOCK) {
        if (!timerfd_take(t, &val)) return -EAGAIN;
    } else {
        long r = poll_src_wait_one(&t->src, POLLIN, timerfd_take(t, &val), POLL_FOREVER);
        if (r) return r;
    }
    return fop_copy_to(buf, &val, 8) ? -EFAULT : 8;
}

static int timerfd_poll_vfs(vfs_file_t *file)
{
    timerfd_t *t = (timerfd_t *)file->inode->priv;
    return __atomic_load_n(&t->expirations, __ATOMIC_SEQ_CST) ? POLLIN : 0;
}

static struct poll_src *timerfd_poll_src(vfs_file_t *file) { return &((timerfd_t *)file->inode->priv)->src; }

static int timerfd_close_vfs(vfs_file_t *file)
{
    timerfd_t   *t  = (timerfd_t *)file->inode->priv;
    uint64_t f = spin_lock_irq(&timerfd_lock);
    timeq_del(&timerfd_q, &t->due);
    spin_unlock_irq(&timerfd_lock, f);
    kfree(t);
    file->inode->priv = NULL;   /* vfs_close frees the inode (avoid double free) */
    return 0;
}

static vfs_fops_t timerfd_fops = {
    .anon_name = "[timerfd]",
    .read  = timerfd_read_vfs,
    .poll  = timerfd_poll_vfs,
    .poll_src = timerfd_poll_src,
    .close = timerfd_close_vfs,
};

typedef struct { int32_t tv_sec; int32_t tv_nsec; } linux_itimerspec_old_t;
typedef struct { linux_timespec_t it_interval; linux_timespec_t it_value; } linux_itimerspec_t;

static long sys_timerfd_create(int clockid, int flags)
{
    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC && clockid != CLOCK_BOOTTIME)
        return -EINVAL;
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    if (ptimer_service_start()) return -ENOMEM;
    timerfd_t *t = kmalloc(sizeof(*t));
    if (!t) return -ENOMEM;
    memset(t, 0, sizeof(*t));
    t->clockid = clockid;
    t->flags   = flags;
    poll_src_init(&t->src);

    vfs_inode_t *in = kmalloc(sizeof(*in));
    if (!in) { kfree(t); return -ENOMEM; }
    memset(in, 0, sizeof(*in));
    in->fops     = &timerfd_fops;
    in->priv     = t;
    in->refcount = 1;

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { kfree(in); kfree(t); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    f->flags    = anon_file_flags(flags);

    int fd = fd_alloc_own(f, in, flags & O_CLOEXEC);
    if (fd < 0) { kfree(f); kfree(in); kfree(t); }
    return fd;
}

/* fd's timerfd, as Linux timerfd_fget: *err is EBADF when fd is not open and
 * EINVAL when it is open on something else (LTP timerfd_settime01/gettime01).
 * The file comes back held in *held (fput it): the callers copy to user memory,
 * which may sleep while a sibling thread closes the fd. */
static timerfd_t *fd_to_timerfd(int fd, vfs_file_t **held, long *err)
{
    process_t  *p = task_current();
    vfs_file_t *f = fget(p->fds, fd);
    *held = NULL;
    *err = f ? -EINVAL : -EBADF;
    if (!f) return NULL;
    if (!f->inode || f->inode->fops != &timerfd_fops) { fput(f); return NULL; }
    *held = f;
    return (timerfd_t *)f->inode->priv;
}

/* t's setting as timerfd_gettime gives it; timerfd_lock held */
static void timerfd_left(const timerfd_t *t, uint64_t now, linux_itimerspec_t *o)
{
    uint64_t left = t->due.queued && t->due.at > now ? t->due.at - now : 0;
    if (t->parked) left = t->interval_ns - (now > t->due.at ? (now - t->due.at) % t->interval_ns : 0);
    o->it_value.tv_sec     = (int64_t)(left / 1000000000UL);
    o->it_value.tv_nsec    = (int64_t)(left % 1000000000UL);
    o->it_interval.tv_sec  = (int64_t)(t->interval_ns / 1000000000UL);
    o->it_interval.tv_nsec = (int64_t)(t->interval_ns % 1000000000UL);
}

static long sys_timerfd_settime(int fd, int flags,
                                const linux_itimerspec_t *unew,
                                linux_itimerspec_t *uold)
{
    /* as Linux: the value and the flags are checked before the fd */
    linux_itimerspec_t kn;
    if (copy_from_user(&kn, unew, sizeof(kn)) != 0) return -EFAULT;
    if (flags & ~3) return -EINVAL;
    if (kn.it_value.tv_sec < 0 || kn.it_interval.tv_sec < 0 ||
        (uint64_t)kn.it_value.tv_nsec >= 1000000000UL ||
        (uint64_t)kn.it_interval.tv_nsec >= 1000000000UL) return -EINVAL;
    long terr;
    vfs_file_t *tf;
    timerfd_t *t = fd_to_timerfd(fd, &tf, &terr);
    if (!t) return terr;


    uint64_t new_interval_ns = ns_capped(kn.it_interval.tv_sec, kn.it_interval.tv_nsec);
    uint64_t new_value_ns    = ns_capped(kn.it_value.tv_sec, kn.it_value.tv_nsec);

    uint64_t now = mono_ns(), at = 0;
    if (new_value_ns && !(flags & 1 /* TFD_TIMER_ABSTIME */)) {
        at = now + new_value_ns;
    } else if (new_value_ns) {
        /* an instant on the timer's own clock; CLOCK_REALTIME moves onto the
         * monotonic one (a later settimeofday does not move it) */
        at = new_value_ns;
        int64_t tno = timens_offset_ns(t->clockid);   /* the namespace's clock to the host's */
        if (tno) at = (int64_t)at > tno ? (uint64_t)((int64_t)at - tno) : now;
        if (t->clockid == CLOCK_REALTIME) {
            int64_t rs, rn; real_time(&rs, &rn);
            uint64_t real_now = (uint64_t)rs * 1000000000UL + (uint64_t)rn;
            at = at > real_now ? now + (at - real_now) : now;
        } else if (t->clockid == CLOCK_BOOTTIME) {   /* BOOTTIME = MONOTONIC + time in suspend */
            int64_t bs, bn; clock_boot_offset(&bs, &bn);
            uint64_t off = (uint64_t)bs * 1000000000UL + (uint64_t)bn;
            at = at > off ? at - off : now;
        }
    }

    linux_itimerspec_t ko;
    uint64_t f = spin_lock_irq(&timerfd_lock);
    timerfd_left(t, now, &ko);
    t->interval_ns = new_interval_ns;
    t->expirations = 0;
    t->parked = 0;
    if (new_value_ns) timeq_set(&timerfd_q, &t->due, at);
    else              timeq_del(&timerfd_q, &t->due);   /* disarm */
    spin_unlock_irq(&timerfd_lock, f);
    fput(tf);
    if (new_value_ns) ptimer_service_by(at);
    return uold && copy_to_user(uold, &ko, sizeof(ko)) ? -EFAULT : 0;
}

static long sys_timerfd_gettime(int fd, linux_itimerspec_t *ucur)
{
    long terr;
    vfs_file_t *tf;
    timerfd_t *t = fd_to_timerfd(fd, &tf, &terr);
    if (!t) return terr;

    linux_itimerspec_t ko;
    uint64_t now = mono_ns();
    uint64_t f = spin_lock_irq(&timerfd_lock);
    timerfd_left(t, now, &ko);
    spin_unlock_irq(&timerfd_lock, f);
    fput(tf);   /* ko is a copy: the file may go now */
    return copy_to_user(ucur, &ko, sizeof(ko)) ? -EFAULT : 0;
}

/* ── memfd_create ────────────────────────────────────────── */

static long anon_file_install(vfs_inode_t *in, vfs_file_t *f, int cloexec);

static long sys_memfd_create(const char *uname, unsigned int flags)
{
    /* As Linux: CLOEXEC, ALLOW_SEALING, HUGETLB (with a page size in bits 26-31
     * only then), NOEXEC_SEAL and EXEC (not both); a name of at most 249 bytes
     * (MFD_NAME_MAX_LEN): longer is EINVAL, not cut (LTP memfd_create02). */
    unsigned huge = (flags >> 26) & 0x3f;
    if (flags & ~(0x1fu | (0x3fu << 26))) return -EINVAL;
    if (huge && !(flags & 4)) return -EINVAL;
    if ((flags & 0x18) == 0x18) return -EINVAL;
    /* MFD_HUGETLB: a hugetlbfs file of 2 MB pages, the one size there is
     * (the default, or MFD_HUGE_2MB); another is ENODEV, as Linux with no such
     * hstate (LTP memfd_create03/04 were EINVAL for every size) */
    if ((flags & 4) && huge && huge != 21) return -ENODEV;
    char kname[251];
    long nl = strncpy_from_user(kname, uname, sizeof(kname));
    if (nl < 0) return -EFAULT;
    if (nl > 249) return -EINVAL;
    /* Create an anonymous tmpfs file backed by ramfs */
    /* Use ramfs to allocate an inode; return an fd */
    vfs_inode_t *in = (flags & 4) ? hugetlbfs_create_anon() : ramfs_create_anon();
    if (!in) return -ENOMEM;

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { in->iops->evict(in); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    in->memfd   = 1;
    /* Linux's memfd is 0777 (0666 with MFD_NOEXEC_SEAL): fexecve of one runs
     * (runc copies itself into a memfd); 0600 failed exec for want of an x bit */
    in->mode    = S_IFREG | ((flags & 8) ? 0666 : 0777);
    /* without MFD_ALLOW_SEALING the memfd is sealed against seals (Linux) */
    in->seals   = (flags & 2) ? ((flags & 8) ? 0x20 /* F_SEAL_EXEC */ : 0) : 0x0001 /* F_SEAL_SEAL */;
    return anon_file_install(in, f, flags & 1 /* MFD_CLOEXEC */);
}

/* A new nameless file's fd, read-write: f (zeroed, from the heap) on in. */
static long anon_file_install(vfs_inode_t *in, vfs_file_t *f, int cloexec)
{
    f->inode    = in;
    f->flags    = O_RDWR;
    f->refcount = 0;   /* fd_alloc takes the +1; close() frees */
    in->born_open = 1;

    process_t *p = task_current();
    /* before the fd is visible: a sibling's close drops this count */
    atomic_fetch_add32((volatile uint32_t *)&in->open_refs, 1);
    int fd = fd_alloc_from(p->fds, f, 0, cloexec);
    if (fd < 0) {
        vfs_inode_put(in);   /* nameless: it goes with its last open */
        kfree(f);
    }
    return fd;
}

/* ── memfd_secret ──────────────────────────────────────────
 * Linux's secret memory: an fd whose pages only its mappings reach. Only
 * O_CLOEXEC is a flag (EINVAL else). The file cannot be read or written, only
 * sized with ftruncate and mapped MAP_SHARED (EINVAL for a private mapping);
 * a mapping is locked (RLIMIT_MEMLOCK, EAGAIN past it), never swapped and
 * left out of core dumps; no other process reads it, through ptrace,
 * /proc/<pid>/mem or process_vm_readv (VMA_SECRET). Linux also takes the pages
 * out of the kernel's direct map; Ranix maps all RAM there in large pages, so
 * they stay in it, reached only by the kernel's own code. A forked child shares
 * the mapping, as on Linux. */
static long sys_memfd_secret(unsigned int flags)
{
    if (flags & ~(unsigned)O_CLOEXEC) return -EINVAL;
    vfs_inode_t *in = ramfs_create_secret();
    if (!in) return -ENOMEM;
    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { in->iops->evict(in); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    in->mode = S_IFREG | 0600;   /* Linux: an anonymous inode, 0600 */
    return anon_file_install(in, f, (flags & O_CLOEXEC) != 0);
}

/* ── inotify ─────────────────────────────────────────────── */

#define IN_ACCESS        0x00000001u
#define IN_MODIFY        0x00000002u
#define IN_ATTRIB        0x00000004u
#define IN_CREATE        0x00000100u
#define IN_DELETE        0x00000200u
#define IN_MOVED_FROM    0x00000040u
#define IN_MOVED_TO      0x00000080u
#define IN_DELETE_SELF   0x00000400u
#define IN_MOVE_SELF     0x00000800u
#define IN_UNMOUNT       0x00002000u
#define IN_IGNORED       0x00008000u
#define IN_ALL_EVENTS    0x00000ffffu

#define IN_Q_OVERFLOW    0x00004000u
#define IN_ONLYDIR       0x01000000u
#define IN_DONT_FOLLOW   0x02000000u
#define IN_MASK_CREATE   0x10000000u
#define IN_MASK_ADD      0x20000000u

/* Limits, per real uid as on Linux; /proc/sys/fs/inotify sets them (root). */
unsigned long inotify_max_user_instances = 128;
unsigned long inotify_max_user_watches   = 65536;
unsigned long inotify_max_queued_events  = 16384;

typedef struct inot_watch {
    struct inot_watch *next, **pprev;     /* its instance's */
    struct inot_watch *hnext, **hpprev;   /* its path's slot in inot_hash */
    struct inotify *inst;
    int      wd;
    uint32_t mask;
    uint32_t sdev;      /* the filesystem it is on */
    unsigned long scope; /* vfs_watch_scope: a path means the same only within one */
    char    *path;      /* canonical; a PATH_MAX buffer, a move rewrites it */
} inot_watch_t;

typedef struct inot_evt {
    struct inot_evt *next;
    int      wd;
    uint32_t mask;
    uint32_t cookie;     /* the rename a MOVED_FROM/MOVED_TO belongs to */
    uint32_t namelen;    /* with its NUL; 0: no name */
    char     name[];
} inot_evt_t;

typedef struct inotify {
    struct inotify *next;
    uid_t         uid;          /* whose limits it counts against */
    int           wd_next;
    int           nwatches;
    inot_watch_t *watches;
    spinlock_t    lock;
    struct poll_src src;
    inot_evt_t   *head, *tail;
    unsigned long nevts;
    int           overflowed;   /* an IN_Q_OVERFLOW waits in the queue */
} inotify_t;

/* The watches by path, in hash slots: an event on a path
 * whose slot is empty has no watch to find, and goes without taking the pool
 * lock or walking every watch of every instance. Every open, read and exec
 * made that walk under one lock: four CPUs starting processes spent 37% of
 * their time in it on Casper's Debian (12-20). A watch is in the slot of
 * its path from when it is added to when it is freed, and moves slot when a
 * rename rewrites its path. Collisions only cost the walk. */
#define INOT_HASH_N 4096
static inot_watch_t *inot_hash[INOT_HASH_N];

static uint32_t inot_slot(const char *p)
{
    uint32_t h = 2166136261u;   /* FNV-1a */
    for (; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h & (INOT_HASH_N - 1);
}

/* All links are made and cut under inot_pool_lock. An event looks only at the watches in
 * its path's slot: walking all of an instance's made each read of a file indexer with a
 * watch on every directory cost as much as there are directories (12-29). */
static void inot_hash_in(inot_watch_t *w)
{
    inot_watch_t **slot = &inot_hash[inot_slot(w->path)];
    w->hnext = *slot;
    w->hpprev = slot;
    if (*slot) (*slot)->hpprev = &w->hnext;
    __atomic_store_n(slot, w, __ATOMIC_SEQ_CST);
}

static void inot_hash_out(inot_watch_t *w)
{
    if (w->hnext) w->hnext->hpprev = w->hpprev;
    __atomic_store_n(w->hpprev, w->hnext, __ATOMIC_SEQ_CST);
}

static int inot_maybe_watched(const char *path)
{
    return __atomic_load_n(&inot_hash[inot_slot(path)], __ATOMIC_SEQ_CST) != NULL;
}

/* caller holds inot_pool_lock and the instance's lock */
static void inot_watch_end(inot_watch_t *w)
{
    inot_hash_out(w);
    if (w->next) w->next->pprev = w->pprev;
    *w->pprev = w->next;
    w->inst->nwatches--;
    kfree(w->path);
    kfree(w);
}

/* Already canonical as path_normalize makes it: absolute, no empty, "." or
 * ".." component, no trailing slash. Then the filter can be asked before a
 * copy is made to normalize. */
static int path_is_canonical(const char *p)
{
    if (p[0] != '/') return 0;
    if (!p[1]) return 1;
    for (const char *c = p; *c; c++) {
        if (*c != '/') continue;
        const char *n = c + 1;
        if (*n == '/' || *n == '\0') return 0;
        if (n[0] == '.' && (n[1] == '/' || n[1] == '\0')) return 0;
        if (n[0] == '.' && n[1] == '.' && (n[2] == '/' || n[2] == '\0')) return 0;
    }
    return 1;
}

/* every live instance; event delivery walks it under inot_pool_lock, then
 * each instance's lock */
static inotify_t *inot_list;
static spinlock_t inot_pool_lock = SPINLOCK_INIT;

/* caller holds inst->lock. A full queue takes one IN_Q_OVERFLOW (wd -1) and
 * drops what follows until that is read, as Linux. */
static void inot_queue(inotify_t *inst, int wd, uint32_t mask, uint32_t cookie, const char *name)
{
    /* the same event as the last one still unread is not queued again, as
     * Linux's inotify_merge (LTP inotify02: a directory moved twice, one
     * IN_MOVE_SELF) */
    inot_evt_t *l = inst->tail;
    if (l && l->wd == wd && l->mask == mask && l->cookie == cookie &&
        strcmp(l->namelen ? l->name : "", name ? name : "") == 0)
        return;
    if (inst->nevts >= inotify_max_queued_events) {
        if (inst->overflowed) return;
        inst->overflowed = 1;
        wd = -1; mask = IN_Q_OVERFLOW; cookie = 0; name = NULL;
    }
    size_t nl = (name && name[0]) ? strlen(name) + 1 : 0;
    inot_evt_t *e = kmalloc(sizeof(*e) + nl);
    if (!e) return;
    e->wd = wd; e->mask = mask; e->cookie = cookie; e->namelen = (uint32_t)nl;
    if (nl) memcpy(e->name, name, nl);
    if (inst->tail) inst->tail->next = e; else inst->head = e;
    inst->tail = e;
    inst->nevts++;
    poll_src_wake(&inst->src, POLLIN_SET);
}

/* An event on path, for watches on path itself (name NULL) or on the directory
 * it is in (name set). Two are about the watch: DELETE_SELF ends it (IN_IGNORED
 * follows), and MOVE_SELF, whose name is the new path, moves it and every
 * watch below it there. */
static void inotify_deliver_canon(const char *path, uint32_t mask, const char *name);
static void dnotify_deliver(const char *dir, uint32_t mask);

/* watches hold canonical paths ("dir/./x" is "dir/x"), so events are made so too */
static volatile int dn_used;

static void inotify_deliver_event(const char *path, uint32_t mask, const char *name)
{
    path = vfs_path_text(path);
    /* nothing watches this path or its directory's names: done (a rename
     * rewrites watches below it, so it always walks) */
    if ((mask & IN_ALL_EVENTS) != IN_MOVE_SELF && !(name && dn_used) &&
        path_is_canonical(path) && !inot_maybe_watched(path))
        return;
    size_t n = strlen(path);
    char *p = n < PATH_MAX ? kmalloc(PATH_MAX) : NULL;
    if (!p) return;
    memcpy(p, path, n + 1);
    path_normalize(p);
    char *np = NULL;
    if ((mask & IN_ALL_EVENTS) == IN_MOVE_SELF && name && (np = kmalloc(PATH_MAX))) {
        strncpy(np, vfs_path_text(name), PATH_MAX - 1); np[PATH_MAX - 1] = '\0';
        path_normalize(np);
        name = np;
    }
    inotify_deliver_canon(p, mask, name);
    if (name) dnotify_deliver(p, mask);   /* an entry of directory p */
    kfree(np);
    kfree(p);
}

/* ── dnotify (fcntl F_NOTIFY) ────────────────────────────────
 * The old directory watch, on the inotify hook: an open directory asks for a
 * signal (SIGIO, or F_SETSIG's) to its process when an entry in it is read,
 * written, made, removed, renamed or changes attributes. Without DN_MULTISHOT
 * one signal ends it; closing the fd ends it (Linux dnotify_flush). */
#define DN_ACCESS     0x00000001u
#define DN_MODIFY     0x00000002u
#define DN_CREATE     0x00000004u
#define DN_DELETE     0x00000008u
#define DN_RENAME     0x00000010u
#define DN_ATTRIB     0x00000020u
#define DN_MULTISHOT  0x80000000u
#define DN_MAX        64

typedef struct {
    vfs_file_t *file;      /* the directory's open file; NULL: a free slot */
    void       *owner_fds; /* the fd table that registered it, for close */
    pid_t       tgid;      /* who hears it */
    uint32_t    mask;
    char       *path;      /* canonical, kmalloc'd */
    unsigned long scope;   /* vfs_watch_scope */
} dnotify_t;

static dnotify_t dn_pool[DN_MAX];
static spinlock_t dn_lock = SPINLOCK_INIT;

/* the inotify event an entry change is, as DN_* (Linux convert_arg, inverted) */
static uint32_t dn_bits_of(uint32_t ev)
{
    uint32_t d = 0;
    if (ev & IN_ACCESS)                     d |= DN_ACCESS;
    if (ev & IN_MODIFY)                     d |= DN_MODIFY;
    if (ev & (IN_CREATE | IN_MOVED_TO))     d |= DN_CREATE;
    if (ev & (IN_DELETE | IN_MOVED_FROM))   d |= DN_DELETE;
    if (ev & (IN_MOVED_FROM | IN_MOVED_TO)) d |= DN_RENAME;
    if (ev & IN_ATTRIB)                     d |= DN_ATTRIB;
    return d;
}

static void dn_free_slot(dnotify_t *d, char **path_out)
{
    *path_out = d->path;
    d->file = NULL;
    d->path = NULL;
    __atomic_sub_fetch(&dn_used, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&vfs_inotify_users, 1, __ATOMIC_RELAXED);
}

/* an entry of the canonical directory dir changed: signal who asked */
static void dnotify_deliver(const char *dir, uint32_t mask)
{
    if (!dn_used) return;
    uint32_t bits = dn_bits_of(mask);
    if (!bits) return;
    unsigned long scope = vfs_watch_scope();
    pid_t who[DN_MAX];
    int sig[DN_MAX], n = 0;
    char *drop[DN_MAX];
    int nd = 0;
    uint64_t f = spin_lock_irq(&dn_lock);
    for (int i = 0; i < DN_MAX; i++) {
        dnotify_t *d = &dn_pool[i];
        if (!d->file || !(d->mask & bits) || d->scope != scope || strcmp(d->path, dir) != 0) continue;
        who[n] = d->tgid;
        sig[n++] = d->file->owner_sig ? d->file->owner_sig : SIGIO;
        if (!(d->mask & DN_MULTISHOT)) dn_free_slot(d, &drop[nd++]);
    }
    spin_unlock_irq(&dn_lock, f);
    for (int i = 0; i < nd; i++) kfree(drop[i]);
    for (int i = 0; i < n; i++) {
        process_t *p = proc_get(who[i]);
        if (p) { task_signal_group(p, sig[i]); proc_put(p); }
    }
}

/* f is closed by owner_fds (NULL: its last reference went): its watches end */
void vfs_dnotify_flush(vfs_file_t *f, void *owner_fds)
{
    if (!dn_used) return;
    char *drop[DN_MAX];
    int nd = 0;
    uint64_t fl = spin_lock_irq(&dn_lock);
    for (int i = 0; i < DN_MAX; i++)
        if (dn_pool[i].file == f && (!owner_fds || dn_pool[i].owner_fds == owner_fds))
            dn_free_slot(&dn_pool[i], &drop[nd++]);
    spin_unlock_irq(&dn_lock, fl);
    for (int i = 0; i < nd; i++) kfree(drop[i]);
}

/* fcntl(fd, F_NOTIFY, arg) */
static long dnotify_fcntl(vfs_file_t *f, unsigned long arg)
{
    process_t *cur = task_current();
    uint32_t mask = (uint32_t)arg & (DN_ACCESS | DN_MODIFY | DN_CREATE | DN_DELETE |
                                     DN_RENAME | DN_ATTRIB | DN_MULTISHOT);
    if (!(mask & ~DN_MULTISHOT)) {          /* nothing asked: stop watching */
        vfs_dnotify_flush(f, cur->fds);
        return 0;
    }
    if (!f->inode || !S_ISDIR(f->inode->mode)) return -ENOTDIR;
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    const char *src = f->lpath ? f->lpath : f->path;
    if (src[0] != '/') { kfree(path); return -EINVAL; }
    strncpy(path, src, PATH_MAX - 1);
    path[PATH_MAX - 1] = '\0';
    path_normalize(path);
    /* the caller's process hears it, as Linux's __f_setown in fcntl_dirnotify */
    vfs_file_set_owner(f, (int)cur->tgid, F_OWNER_PID);
    if (!vfs_inotify_hook) vfs_inotify_hook = inotify_deliver_event;
    uint64_t fl = spin_lock_irq(&dn_lock);
    dnotify_t *slot = NULL;
    for (int i = 0; i < DN_MAX; i++) {
        dnotify_t *d = &dn_pool[i];
        if (d->file == f && d->owner_fds == cur->fds) {   /* again: the masks add up */
            d->mask |= mask;
            spin_unlock_irq(&dn_lock, fl);
            kfree(path);
            return 0;
        }
        if (!d->file && !slot) slot = d;
    }
    if (!slot) { spin_unlock_irq(&dn_lock, fl); kfree(path); return -ENOSPC; }
    slot->file = f;
    slot->owner_fds = cur->fds;
    slot->tgid = cur->tgid;
    slot->mask = mask;
    slot->path = path;
    slot->scope = vfs_watch_scope();
    __atomic_add_fetch(&dn_used, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&vfs_inotify_users, 1, __ATOMIC_RELAXED);
    spin_unlock_irq(&dn_lock, fl);
    return 0;
}

static void inotify_deliver_canon(const char *path, uint32_t mask, const char *name)
{
    uint32_t ev = mask & IN_ALL_EVENTS;
    unsigned long scope = vfs_watch_scope();
    uint32_t cookie = (ev & (IN_MOVED_FROM | IN_MOVED_TO)) ? vfs_inotify_cookie : 0;
    size_t pl_len = strlen(path);
    if (ev != IN_MOVE_SELF && !inot_maybe_watched(path)) return;
    uint64_t pl = spin_lock_irq(&inot_pool_lock);
    if (ev != IN_MOVE_SELF) {
        for (inot_watch_t *wt = inot_hash[inot_slot(path)], *next; wt; wt = next) {
            next = wt->hnext;
            if (wt->scope != scope || strcmp(wt->path, path) != 0) continue;
            inotify_t *inst = wt->inst;
            uint64_t f = spin_lock_irq(&inst->lock);
            if (ev != IN_DELETE_SELF) {
                if (wt->mask & ev) inot_queue(inst, wt->wd, mask, cookie, name);
            } else {
                if (wt->mask & IN_DELETE_SELF) inot_queue(inst, wt->wd, IN_DELETE_SELF, 0, NULL);
                inot_queue(inst, wt->wd, IN_IGNORED, 0, NULL);
                inot_watch_end(wt);
            }
            spin_unlock_irq(&inst->lock, f);
        }
        spin_unlock_irq(&inot_pool_lock, pl);
        return;
    }
    /* what moved, and all below it: those can be in any slot */
    for (inotify_t *inst = inot_list; inst; inst = inst->next) {
        uint64_t f = spin_lock_irq(&inst->lock);
        for (inot_watch_t *wt = inst->watches; wt; wt = wt->next) {
            if (wt->scope != scope || strncmp(wt->path, path, pl_len) != 0) continue;
            int self = !wt->path[pl_len];
            if (!self && wt->path[pl_len] != '/') continue;
            if (self && (wt->mask & IN_MOVE_SELF)) inot_queue(inst, wt->wd, IN_MOVE_SELF, 0, NULL);
            if (!name) continue;
            size_t nl = strlen(name), rest = strlen(wt->path + pl_len);
            if (nl + rest >= PATH_MAX) continue;
            inot_hash_out(wt);
            memmove(wt->path + nl, wt->path + pl_len, rest + 1);
            memcpy(wt->path, name, nl);
            inot_hash_in(wt);
        }
        spin_unlock_irq(&inst->lock, f);
    }
    spin_unlock_irq(&inot_pool_lock, pl);
}

static int inotify_nonempty(const inotify_t *inst) { return __atomic_load_n(&inst->head, __ATOMIC_ACQUIRE) != NULL; }

/* As many whole events as fit in len, as Linux returns them; EINVAL if not
 * even the first does. */
static ssize_t inotify_read_vfs(vfs_file_t *file, void *buf, size_t len)
{
    inotify_t *inst = (inotify_t *)file->inode->priv;
    if (!inst) return -EBADF;
    size_t cap = len < 65536 ? len : 65536;
    uint8_t *kb = kmalloc(cap ? cap : 1);
    if (!kb) return -ENOMEM;
    while (1) {
        uint64_t f = spin_lock_irq(&inst->lock);
        size_t out = 0;
        while (inst->head) {
            inot_evt_t *e = inst->head;
            /* struct inotify_event { int wd; u32 mask; u32 cookie; u32 len; char name[]; },
             * the name NUL-padded to a multiple of 4 */
            uint32_t padded = (e->namelen + 3) & ~3u;
            size_t evsize = 16 + padded;
            if (out + evsize > cap) break;   /* staged: the copy out can fault, this lock is IRQ-off */
            uint8_t *ev = kb + out;
            memset(ev, 0, evsize);
            memcpy(ev,      &e->wd,     4);
            memcpy(ev +  4, &e->mask,   4);
            memcpy(ev +  8, &e->cookie, 4);
            memcpy(ev + 12, &padded,    4);
            if (e->namelen) memcpy(ev + 16, e->name, e->namelen);
            if (e->mask == IN_Q_OVERFLOW) inst->overflowed = 0;
            inst->head = e->next;
            if (!inst->head) inst->tail = NULL;
            inst->nevts--;
            kfree(e);
            out += evsize;
        }
        int pending = inst->head != NULL;
        if (out) {
            spin_unlock_irq(&inst->lock, f);
            ssize_t r = fop_copy_to(buf, kb, out) ? -14 : (ssize_t)out;
            kfree(kb);
            return r;
        }
        if (pending) { spin_unlock_irq(&inst->lock, f); kfree(kb); return -EINVAL; }   /* first one too big */
        if (file->flags & O_NONBLOCK) { spin_unlock_irq(&inst->lock, f); kfree(kb); return -EAGAIN; }
        spin_unlock_irq(&inst->lock, f);
        long r = poll_src_wait(&inst->src, POLLIN, inotify_nonempty(inst), POLL_FOREVER);
        if (r) { kfree(kb); return r; }
    }
}

static int inotify_poll_vfs(vfs_file_t *file)
{
    inotify_t *inst = (inotify_t *)file->inode->priv;
    return inst && inotify_nonempty(inst) ? POLLIN_SET : 0;
}

static struct poll_src *inotify_poll_src(vfs_file_t *file) { return &((inotify_t *)file->inode->priv)->src; }

/* the last reference: out of the list (no event reaches it after), then freed */
static int inotify_close_vfs(vfs_file_t *file)
{
    inotify_t *inst = (inotify_t *)file->inode->priv;
    file->inode->priv = NULL;   /* vfs_close frees the inode */
    if (!inst) return 0;
    uint64_t f = spin_lock_irq(&inot_pool_lock);
    for (inotify_t **pp = &inot_list; *pp; pp = &(*pp)->next)
        if (*pp == inst) { *pp = inst->next; break; }
    __atomic_sub_fetch(&vfs_inotify_users, 1, __ATOMIC_RELAXED);
    spin_unlock_irq(&inot_pool_lock, f);
    for (int more = 1; more; ) {      /* an event may still find one by its path, and end it, until it is out */
        f = spin_lock_irq(&inot_pool_lock);
        uint64_t fi = spin_lock_irq(&inst->lock);
        if (inst->watches) inot_watch_end(inst->watches);
        more = inst->watches != NULL;
        spin_unlock_irq(&inst->lock, fi);
        spin_unlock_irq(&inot_pool_lock, f);
    }
    for (inot_evt_t *e = inst->head, *ne; e; e = ne) { ne = e->next; kfree(e); }
    kfree(inst);
    return 0;
}

/* FIONREAD: the bytes a read would take now, every queued event with its
 * padded name, as Linux's inotify_ioctl. Qt's file watcher (every KDE daemon)
 * asks it each time poll says readable; ENOTTY sent it round again at once,
 * and kactivitymanagerd, plasmashell and kwin spun a CPU each while idle
 * (Casper, 12-15: 183,000 calls in 12 s). */
static int inotify_ioctl_vfs(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
    if (cmd != 0x541B /* FIONREAD */) return -ENOTTY;
    inotify_t *inst = (inotify_t *)file->inode->priv;
    if (!inst) return -EBADF;
    uint32_t n = 0;
    uint64_t f = spin_lock_irq(&inst->lock);
    for (inot_evt_t *e = inst->head; e; e = e->next) n += 16 + ((e->namelen + 3) & ~3u);
    spin_unlock_irq(&inst->lock, f);
    int v = (int)n;
    return copy_to_user((void *)arg, &v, sizeof v) ? -EFAULT : 0;
}

static vfs_fops_t inotify_fops = {
    .anon_name = "inotify",
    .takes_async = 1,
    .read  = inotify_read_vfs,
    .poll  = inotify_poll_vfs,
    .poll_src = inotify_poll_src,
    .ioctl = inotify_ioctl_vfs,
    .close = inotify_close_vfs,
};

static void inotify_sb_gone(uint32_t sdev);

static long sys_inotify_init1(int flags)
{
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    /* register the VFS hook on first call */
    if (!vfs_inotify_hook) vfs_inotify_hook = inotify_deliver_event;
    if (!vfs_sb_gone_hook) vfs_sb_gone_hook = inotify_sb_gone;
    process_t *p = task_current();

    inotify_t *inst = kmalloc(sizeof(*inst));
    vfs_inode_t *in = kmalloc(sizeof(*in));
    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!inst || !in || !f) { kfree(inst); kfree(in); kfree(f); return -ENOMEM; }
    inst->uid     = p->uid;
    inst->wd_next = 1;
    inst->lock    = (spinlock_t)SPINLOCK_INIT;
    poll_src_init(&inst->src);

    uint64_t pl = spin_lock_irq(&inot_pool_lock);
    unsigned long mine = 0;
    for (inotify_t *i = inot_list; i; i = i->next) if (i->uid == inst->uid) mine++;
    if (mine >= inotify_max_user_instances) {
        spin_unlock_irq(&inot_pool_lock, pl);
        kfree(inst); kfree(in); kfree(f);
        return -EMFILE;
    }
    inst->next = inot_list;
    inot_list  = inst;
    __atomic_add_fetch(&vfs_inotify_users, 1, __ATOMIC_RELAXED);
    spin_unlock_irq(&inot_pool_lock, pl);

    in->fops     = &inotify_fops;
    in->priv     = inst;
    in->refcount = 1;
    f->flags    = O_RDONLY | (flags & O_NONBLOCK);   /* Linux opens inotify read-only */

    int fd = fd_alloc_own(f, in, flags & O_CLOEXEC);
    if (fd < 0) {
        inotify_close_vfs(f);
        kfree(f); kfree(in);
    }
    return fd;
}

static long inotify_add_watch_inst(inotify_t *inst, const char *upath, uint32_t mask);

static long sys_inotify_add_watch(int ifd, const char *upath, uint32_t mask)
{
    process_t  *p = task_current();
    vfs_file_t *ff = fget(p->fds, ifd);   /* held: the path is copied in from user memory */
    long r = -EBADF;
    if (ff && ff->inode && ff->inode->fops == &inotify_fops && ff->inode->priv)
        r = inotify_add_watch_inst((inotify_t *)ff->inode->priv, upath, mask);
    if (ff) fput(ff);
    return r;
}

static long inotify_add_watch_inst(inotify_t *inst, const char *upath, uint32_t mask)
{

    if (!(mask & 0x00000fffu)) return -EINVAL;   /* no event requested */
    if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -EINVAL;
    /* events carry the absolute path, so a relative one would never match */
    char *kpath = kmalloc(PATH_MAX);
    if (!kpath) return -ENOMEM;
    int rp = resolve_path(kpath, AT_FDCWD, upath);
    if (rp) { kfree(kpath); return rp; }
    /* what it names is watched, wherever links and /proc/self/fd lead: udevadm settle
     * watches by a descriptor, and waited for ever */
    vfs_file_t *at;
    rp = vfs_open_place(kpath, (mask & IN_ONLYDIR ? O_DIRECTORY : 0) | (mask & IN_DONT_FOLLOW ? O_NOFOLLOW : 0), &at);
    if (rp) { kfree(kpath); return rp; }
    long ar = S_ISLNK(at->inode->mode) ? 0 : access_check(kpath, 4, AT_EACCESS);     /* a watch reads the directory's names */
    if (ar) { fput(at); kfree(kpath); return ar; }
    vfs_stat_t st;
    uint32_t sdev = vfs_stat(kpath, &st) == 0 ? st.sdev : 0;
    const char *text = vfs_path_text(at->lpath || at->path[0] == '/' ? vfs_file_name(at) : kpath);
    memmove(kpath, text, strlen(text) + 1);
    fput(at);
    path_normalize(kpath);   /* "." is the directory: events carry canonical paths */
    inot_watch_t *nw = kmalloc(sizeof(*nw));
    if (!nw) { kfree(kpath); return -ENOMEM; }

    nw->scope = vfs_watch_scope();
    uint64_t pl = spin_lock_irq(&inot_pool_lock);
    uint64_t f = spin_lock_irq(&inst->lock);
    for (inot_watch_t *w = inot_hash[inot_slot(kpath)]; w; w = w->hnext) {
        if (w->inst != inst || w->scope != nw->scope || strcmp(w->path, kpath) != 0) continue;
        int wd = w->wd;
        if (mask & IN_MASK_CREATE) wd = -EEXIST;
        else w->mask = (mask & IN_MASK_ADD) ? (w->mask | mask) : mask;
        spin_unlock_irq(&inst->lock, f);
        spin_unlock_irq(&inot_pool_lock, pl);
        kfree(nw); kfree(kpath);
        return wd;
    }
    unsigned long mine = 0;
    for (inotify_t *i = inot_list; i; i = i->next) if (i->uid == inst->uid) mine += (unsigned long)i->nwatches;
    if (mine >= inotify_max_user_watches) {
        spin_unlock_irq(&inst->lock, f);
        spin_unlock_irq(&inot_pool_lock, pl);
        kfree(nw); kfree(kpath);
        return -ENOSPC;
    }
    nw->wd   = inst->wd_next++;
    nw->mask = mask;
    nw->sdev = sdev;
    nw->path = kpath;
    nw->inst = inst;
    inot_hash_in(nw);
    nw->next = inst->watches;
    nw->pprev = &inst->watches;
    if (nw->next) nw->next->pprev = &nw->next;
    inst->watches = nw;
    inst->nwatches++;
    int wd = nw->wd;
    spin_unlock_irq(&inst->lock, f);
    spin_unlock_irq(&inot_pool_lock, pl);
    return wd;
}

/* The last mount of a filesystem went: every watch on it ends with IN_UNMOUNT
 * then IN_IGNORED, as Linux's fsnotify_unmount_inodes. A reader of such a watch
 * waited for ever (LTP inotify03). One unmount among several, or in another
 * namespace, ends none: systemd lost its watches on cgroup.events to the
 * sandboxes of its services. */
static void inotify_sb_gone(uint32_t sdev)
{
    uint64_t pl = spin_lock_irq(&inot_pool_lock);
    for (inotify_t *inst = inot_list; inst; inst = inst->next) {
        uint64_t f = spin_lock_irq(&inst->lock);
        for (inot_watch_t *wt = inst->watches, *next; wt; wt = next) {
            next = wt->next;
            if (wt->sdev != sdev) continue;
            inot_queue(inst, wt->wd, IN_UNMOUNT, 0, NULL);
            inot_queue(inst, wt->wd, IN_IGNORED, 0, NULL);
            inot_watch_end(wt);
        }
        spin_unlock_irq(&inst->lock, f);
    }
    spin_unlock_irq(&inot_pool_lock, pl);
}

/* the watch ends with an IN_IGNORED, as on Linux */
static long sys_inotify_rm_watch(int ifd, int wd)
{
    FDGET(ref, ifd);
    vfs_file_t *ff = ref.file;
    if (!ff || !ff->inode || ff->inode->fops != &inotify_fops) return -EBADF;
    inotify_t *inst = (inotify_t *)ff->inode->priv;
    if (!inst) return -EBADF;

    long r = -EINVAL;
    uint64_t pl = spin_lock_irq(&inot_pool_lock);
    uint64_t f = spin_lock_irq(&inst->lock);
    for (inot_watch_t *w = inst->watches; w; w = w->next) {
        if (w->wd != wd) continue;
        inot_queue(inst, wd, IN_IGNORED, 0, NULL);
        inot_watch_end(w);
        r = 0;
        break;
    }
    spin_unlock_irq(&inst->lock, f);
    spin_unlock_irq(&inot_pool_lock, pl);
    return r;
}

/* ── signalfd ─────────────────────────────────────────────── */

typedef struct {
    uint64_t   mask;    /* signals monitored */
} signalfd_t;

/* signalfd_siginfo: 128-byte struct passed to read() */
typedef struct {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t _pad2;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  _pad[28];
} __attribute__((packed)) signalfd_siginfo_t;

static void signalfd_fill(signalfd_siginfo_t *o, int sig, int have, const sigqueue_t *si)
{
    memset(o, 0, sizeof(*o));
    o->ssi_signo = (uint32_t)sig;
    if (!have) {
        o->ssi_code = 0x80;   /* SI_KERNEL: nobody sent it */
        return;
    }
    o->ssi_code = si->si_code;
    if (si->si_code == SI_TIMER_ABI) {   /* the record keeps the timer and its overruns there */
        o->ssi_tid     = (uint32_t)si->si_pid;
        o->ssi_overrun = (uint32_t)si->si_uid;
    } else {
        o->ssi_pid = (uint32_t)si->si_pid;
        o->ssi_uid = (uint32_t)si->si_uid;
    }
    if (sig == SIGCHLD) {
        o->ssi_status = (int32_t)si->si_value;
    } else {
        o->ssi_int = (int32_t)si->si_value;
        o->ssi_ptr = si->si_value;
    }
}

/* The signals are the reader's own, not those of whoever made the fd: that one may be
 * gone while a child still holds it. As many as fit go in one read. */
static ssize_t signalfd_read_vfs(vfs_file_t *file, void *buf, size_t len)
{
    signalfd_siginfo_t info;
    signalfd_t *sfd = (signalfd_t *)file->inode->priv;
    process_t  *p   = task_current();
    size_t      max = len / sizeof(info), n = 0;
    sigqueue_t  si;
    int         have, sig;
    if (!max) return -EINVAL;

    if (file->flags & O_NONBLOCK) {
        sig = task_dequeue_signal(p, sfd->mask, &si, &have);
        if (!sig) return -EAGAIN;
    } else {
        long r = poll_src_wait(signal_src(p), POLLIN,
                               (sig = task_dequeue_signal(p, sfd->mask, &si, &have)) != 0, POLL_FOREVER);
        if (r) return r;
    }
    do {
        signalfd_fill(&info, sig, have, &si);
        if (fop_copy_to((uint8_t *)buf + n * sizeof(info), &info, sizeof(info)) != 0) {
            if (!n) return -EFAULT;
            break;
        }
    } while (++n < max && (sig = task_dequeue_signal(p, sfd->mask, &si, &have)) != 0);
    return (ssize_t)(n * sizeof(info));
}

static int signalfd_poll_vfs(vfs_file_t *file)
{
    signalfd_t *sfd = (signalfd_t *)file->inode->priv;
    return task_signal_waiting(task_current(), sfd->mask) ? POLLIN : 0;
}

/* The process that begins to watch it is the one it watches for, as on Linux */
static struct poll_src *signalfd_poll_src(vfs_file_t *file)
{
    (void)file;
    return signal_src(task_current());
}

static int signalfd_close_vfs(vfs_file_t *file)
{
    signalfd_t  *sfd = (signalfd_t *)file->inode->priv;
    kfree(sfd);
    file->inode->priv = NULL;   /* vfs_close frees the inode and the file (avoid double free) */
    return 0;
}

static vfs_fops_t signalfd_fops = {
    .anon_name = "[signalfd]",
    .read  = signalfd_read_vfs,
    .poll  = signalfd_poll_vfs,
    .poll_src = signalfd_poll_src,
    .close = signalfd_close_vfs,
};

static long sys_signalfd4(int fd, const uint64_t *umask, size_t sigsetsize, int flags)
{
    if (!sigset_size_ok(sigsetsize) || (flags & ~(O_NONBLOCK | O_CLOEXEC))) return -EINVAL;
    uint64_t kmask = 0;
    if (umask && sigset_from_user(&kmask, umask) != 0) return -EFAULT;
    /* a read clears what it reports: SIGKILL must not be consumed that way */
    kmask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    process_t *p = task_current();

    if (fd != -1) {
        /* a new mask for an existing signalfd, as Linux: the flags stay as the
         * fd was made, and the fd itself comes back (LTP signalfd01 got 0);
         * an fd that is not a signalfd is EINVAL, not EBADF (signalfd02) */
        FDGET(ref, fd);
        vfs_file_t *f = ref.file;
        if (!f) return -EBADF;
        if (!f->inode || f->inode->fops != &signalfd_fops) return -EINVAL;
        ((signalfd_t *)f->inode->priv)->mask = kmask;
        poll_src_wake(signal_src(p), POLLIN_SET);   /* one of the new ones may be there already */
        return fd;
    }

    signalfd_t *sfd = kmalloc(sizeof(*sfd));
    if (!sfd) return -ENOMEM;
    sfd->mask = kmask;

    vfs_inode_t *in = kmalloc(sizeof(*in));
    if (!in) { kfree(sfd); return -ENOMEM; }
    __builtin_memset(in, 0, sizeof(*in));
    in->fops     = &signalfd_fops;
    in->priv     = sfd;
    in->refcount = 1;

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { kfree(sfd); kfree(in); return -ENOMEM; }
    __builtin_memset(f, 0, sizeof(*f));
    f->flags = anon_file_flags(flags);

    int newfd = fd_alloc_own(f, in, flags & O_CLOEXEC);
    if (newfd < 0) { kfree(f); kfree(sfd); kfree(in); }
    return newfd;
}

