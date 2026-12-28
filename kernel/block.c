/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ino.h>
#include <kernel/block.h>
#include <kernel/scsi.h>
#include <kernel/psi.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/vfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>
#include <kernel/cmdline.h>
#include <kernel/lib/idlist.h>
#include <kernel/kprintf.h>
#include <kernel/capabilities.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/lib/rootspec.h>
#include <kernel/fs/gpt.h>
#include <kernel/fs/mbr.h>
#include <kernel/irq.h>
#include <kernel/time.h>

#define BLKDEV_INIT_CAP 8
/* Largest single block_read/write from the device node. A polled driver keeps
 * IRQs off for the whole transfer, so this bounds that window. */
#define BLKDEV_BULK_BYTES (128u * 1024)

/* An out-of-range request never reaches a driver: a partition must not read or
 * write its neighbour because a filesystem believed a bad number. */
static int block_in_range(const block_device_t *dev, uint64_t lba, uint64_t count)
{
    if (!dev->size_blocks) return 1;     /* a driver that could not size its disk */
    return count <= dev->size_blocks && lba <= dev->size_blocks - count;
}

/* Error handling, as Linux's SCSI midlayer and libata EH do it, in one place
 * for every disk. A command that timed out (the driver says -ETIMEDOUT: no
 * answer, a link that dropped, a device left busy) gets the controller's
 * recovery (dev->recover: ahci resets the link and the port) and is sent
 * again, up to BLOCK_TRIES times in all (sd's SD_MAX_RETRIES). Only then does
 * the caller see the error, as EIO. An error the device answered with (a
 * media error, a refused command) is final at once, as on Linux.
 * io-timeout-fail (sysfs, Linux's fail_io_timeout): the next N commands of
 * the disk time out without reaching it, so this path can be tried. */
#define BLOCK_TRIES 5

/* May a device wait sleep here: a task with the scheduler up, IRQs on, not in
 * an interrupt, no spinlock held. Early boot and atomic callers spin. */
static int block_may_sleep(void)
{
    process_t *t = task_current();
    return t && t->pid && sched_running_now() && irq_enabled() && !in_irq_ctx() &&
           spin_held_count() == 0;
}

#define BLOCK_WAIT_SPIN_NS  20000ULL      /* a cached answer comes within this */
#define BLOCK_WAIT_STEP_MIN 50000ULL      /* a sleep between looks: an eighth of the wait so far, */
#define BLOCK_WAIT_STEP_MAX 2000000ULL    /* so that an answer is seen at most that much late */

int block_wait_spin(int (*done)(void *arg), void *arg, uint64_t timeout_ns, uint64_t spin_ns)
{
    uint64_t start = mono_ns();
    int sleepy = block_may_sleep();
    for (;;) {
        if (done(arg)) return 0;
        uint64_t now = mono_ns();
        if (now - start >= timeout_ns) return done(arg) ? 0 : -ETIMEDOUT;
        uint64_t spun = now - start;
        if (!sleepy || spun < BLOCK_WAIT_SPIN_NS || (spun < spin_ns && !sched_cpu_wanted())) { cpu_relax(); continue; }
        uint64_t step = spun / 8;
        if (step < BLOCK_WAIT_STEP_MIN) step = BLOCK_WAIT_STEP_MIN;
        if (step > BLOCK_WAIT_STEP_MAX) step = BLOCK_WAIT_STEP_MAX;
        task_sleep_until_ns(now + step);
    }
}

int block_wait(int (*done)(void *arg), void *arg, uint64_t timeout_ns)
{
    return block_wait_spin(done, arg, timeout_ns, BLOCK_WAIT_SPIN_NS);
}

enum { BIO_READ, BIO_WRITE, BIO_FLUSH };

static int block_cmd(block_device_t *dev, int op, uint64_t lba, void *buf, uint64_t count)
{
    static const char *const name[] = { "read", "write", "flush" };
    for (int t = 1;; t++) {
        int r;
        int inj = dev->io_timeout_fail;
        if (inj > 0 && __atomic_compare_exchange_n(&dev->io_timeout_fail, &inj, inj - 1, 0,
                                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            r = -ETIMEDOUT;
        else
            r = op == BIO_READ ? dev->read(dev, lba, buf, count)
              : op == BIO_WRITE ? dev->drv_write(dev, lba, buf, count) : dev->flush(dev);
        if (r != -ETIMEDOUT) return r;
        dev->nr_timeouts++;
        if (t >= BLOCK_TRIES) {
            kprintf(KERN_ERR "block: %s: %s lba %lu failed after %d tries\n",
                    dev->name, name[op], (unsigned long)lba, t);
            return -EIO;
        }
        kprintf(KERN_WARN "block: %s: %s lba %lu timed out, resetting (try %d of %d)\n",
                dev->name, name[op], (unsigned long)lba, t + 1, BLOCK_TRIES);
        if (dev->recover) dev->recover(dev);
    }
}

/* After a transfer: the CPU to whoever waits for it. A driver whose disk answers
 * within its first look never sleeps, and a loop of small transfers (a FAT
 * written sector by sector) kept the CPU for 15 s: Linux's submitter always
 * waits for a bio, and gives it up there. */
static void block_pause(void)
{
    if (block_may_sleep()) cond_resched();
}

int block_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
    if (!dev || !dev->read) return -EIO;
    if (!block_in_range(dev, lba, count)) return -EIO;
    unsigned psi = psi_enter(PSI_IO);
    if (dev->ready) dev->ready(dev);
    mutex_lock(&dev->lock);
    uint64_t t0 = arch_mono_ns();
    int r = block_cmd(dev, BIO_READ, lba, buf, count);
    if (r == 0) { dev->nr_reads++; dev->nr_read_secs += count; dev->read_ns += arch_mono_ns() - t0; }
    mutex_unlock(&dev->lock);
    psi_leave(psi);
    block_pause();
    /* the caller's, once: not again for the disk under a partition or a loop file */
    if (r == 0 && !(psi & PSI_IO) && task_current()) task_current()->io.read_bytes += count * BLOCK_SIZE;
    return r;
}

/* The driver call, for a request the protection check has passed. */
int block_write_through(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
    if (!dev->drv_write || !block_in_range(dev, lba, count)) return -EIO;
    unsigned psi = psi_enter(PSI_IO);
    if (dev->ready) dev->ready(dev);
    mutex_lock(&dev->lock);
    uint64_t t0 = arch_mono_ns();
    int r = block_cmd(dev, BIO_WRITE, lba, (void *)buf, count);
    if (r == 0) {
        dev->dirty = 1; dev->nr_writes++; dev->nr_write_secs += count;
        dev->write_ns += arch_mono_ns() - t0;
    }
    mutex_unlock(&dev->lock);
    psi_leave(psi);
    block_pause();
    return r;
}

/* The one place a write to a disk is decided. A protected device refuses here,
 * before any driver runs, so no command leaves for the drive. */
int block_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
    if (!dev || !dev->drv_write) return -EIO;
    if (dev->ro) {
        if (!dev->ro_denied++)
            kprintf(KERN_WARN "block: %s is read-only, write at lba %lu refused\n",
                    dev->name, (unsigned long)lba);
        return -EROFS;
    }
    return block_write_through(dev, lba, buf, count);
}

/* A disk's counters as Linux's 17 fields (Documentation/block/stat.rst): reads,
 * merges, sectors, ms; the same for writes; in flight, busy ms, weighted ms;
 * four for discard, which no driver has; flushes and their ms. Times round up so
 * any transfer shows: LTP tst_dev_bytes_written takes io_ticks == 0 as a broken
 * stat file. */
static uint64_t ms_up(uint64_t ns) { return (ns + 999999) / 1000000; }

void block_stat(const block_device_t *dev, uint64_t f[BLOCK_STAT_FIELDS])
{
    const uint64_t v[BLOCK_STAT_FIELDS] = {
        dev->nr_reads,  0, dev->nr_read_secs,  ms_up(dev->read_ns),
        dev->nr_writes, 0, dev->nr_write_secs, ms_up(dev->write_ns),
        0, ms_up(dev->read_ns + dev->write_ns + dev->flush_ns),
        ms_up(dev->read_ns) + ms_up(dev->write_ns) + ms_up(dev->flush_ns),
        0, 0, 0, 0, dev->nr_flushes, ms_up(dev->flush_ns),
    };
    memcpy(f, v, sizeof(v));
}

static block_device_t **devices;
static int              dev_cnt = 0;
static int              dev_cap = 0;
static spinlock_t       block_lock = SPINLOCK_INIT;

/* Whole sectors go through this kernel buffer, one command per chunk: the drivers
 * poll with IRQs off, where a fault on the caller's buffer could not be taken.
 * NULL (short I/O, or no memory) falls back to the one-sector path. */
static uint8_t *blkdev_bulk_alloc(uint64_t pos, size_t len)
{
    size_t off = (size_t)(pos % BLOCK_SIZE);
    if (off) off = BLOCK_SIZE - off;      /* the unaligned head stays on the stack */
    if (len < off + 2 * BLOCK_SIZE) return NULL;
    size_t sz = (len - off) & ~(size_t)(BLOCK_SIZE - 1);
    return kmalloc(sz < BLKDEV_BULK_BYTES ? sz : BLKDEV_BULK_BYTES);
}

/* byte-addressable view of a block device, exposed as a /dev/<name> node so
 * mount(2), dd and friends can open the disk by path (devtmpfs behaviour). */
static ssize_t blkdev_read(vfs_file_t *f, void *buf, size_t len)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (!bd || !bd->read) return -EIO;
    uint64_t total = bd->size_blocks * BLOCK_SIZE;
    uint64_t pos = (uint64_t)f->pos;
    if (pos >= total) return 0;
    if (len > total - pos) len = (size_t)(total - pos);

    uint8_t  sect[BLOCK_SIZE];
    uint8_t *out  = buf;
    uint8_t *bulk = blkdev_bulk_alloc(pos, len);
    size_t   done = 0;
    ssize_t  err  = -5;
    while (done < len) {
        uint64_t lba = (pos + done) / BLOCK_SIZE;
        uint32_t off = (uint32_t)((pos + done) % BLOCK_SIZE);
        size_t whole = len - done;
        if (whole > BLKDEV_BULK_BYTES) whole = BLKDEV_BULK_BYTES;
        whole &= ~(size_t)(BLOCK_SIZE - 1);
        size_t chunk;
        if (bulk && !off && whole) {
            if (block_read(bd, lba, bulk, whole / BLOCK_SIZE) != 0) break;
            chunk = whole;
            if (fop_copy_to(out + done, bulk, chunk) != 0) { err = -14; break; }
        } else {
            if (block_read(bd, lba, sect, 1) != 0) break;
            chunk = BLOCK_SIZE - off;
            if (chunk > len - done) chunk = len - done;
            if (fop_copy_to(out + done, sect + off, chunk) != 0) { err = -14; break; }
        }
        done += chunk;
    }
    kfree(bulk);
    if (!done && len) return err;
    f->pos += (off_t)done;
    return (ssize_t)done;
}

static ssize_t blkdev_write(vfs_file_t *f, const void *buf, size_t len)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (!bd || !bd->write || !bd->read) return -EIO;
    if (bd->ro) {
        bd->ro_denied++;
        return -EROFS;
    }
    uint64_t total = bd->size_blocks * BLOCK_SIZE;
    uint64_t pos = (uint64_t)f->pos;
    if (pos >= total) return -ENOSPC;
    if (len > total - pos) len = (size_t)(total - pos);

    uint8_t        sect[BLOCK_SIZE];
    const uint8_t *in   = buf;
    uint8_t       *bulk = blkdev_bulk_alloc(pos, len);
    size_t         done = 0;
    ssize_t        err  = -5;
    while (done < len) {
        uint64_t lba   = (pos + done) / BLOCK_SIZE;
        uint32_t off   = (uint32_t)((pos + done) % BLOCK_SIZE);
        size_t   whole = len - done;
        if (whole > BLKDEV_BULK_BYTES) whole = BLKDEV_BULK_BYTES;
        whole &= ~(size_t)(BLOCK_SIZE - 1);
        size_t chunk;
        if (bulk && !off && whole) {
            chunk = whole;
            if (fop_copy_from(bulk, in + done, chunk) != 0) { err = -14; break; }
            if (block_write(bd, lba, bulk, chunk / BLOCK_SIZE) != 0) break;
        } else {
            chunk = BLOCK_SIZE - off;
            if (chunk > len - done) chunk = len - done;
            if (chunk != BLOCK_SIZE && block_read(bd, lba, sect, 1) != 0) break;
            if (fop_copy_from(sect + off, in + done, chunk) != 0) { err = -14; break; }
            if (block_write(bd, lba, sect, 1) != 0) break;
        }
        done += chunk;
    }
    kfree(bulk);
    task_io_dirtied(done);
    if (!done && len) return err;
    f->pos += (off_t)done;
    return (ssize_t)done;
}

/* Linux block ioctls, plus the Ranix one that lifts protection. BLKROSET can set
 * protection but not clear it: a generic tool or script must not be able to make an
 * unknown disk writable, so that takes BLKRANIXALLOW with the disk's identity spelled
 * out, which `fjord disk allow` does. */
#define BLKROSET       0x125D
#define BLKROGET       0x125E
#define BLKRASET       0x1262
#define BLKRAGET       0x1263
#define BLKFRASET      0x1264
#define BLKFRAGET      0x1265
#define BLK_RA_PAGE    4096UL
#define BLK_RA_DEFAULT_PAGES 32UL   /* Linux VM_READAHEAD_PAGES: 128 KiB */
#define BLKGETSIZE     0x1260
#define BLKSSZGET      0x1268
#define BLKGETDISKSEQ  0x80081280u   /* _IOR(0x12, 128, __u64) */
#define BLKGETSIZE64   0x80081272u
#define BLKZEROOUT     0x127F
#define BLKRANIXALLOW  0x12F0
#define BLK_ID_MAX     64

static void ro_set_children(block_device_t *dev, int ro);

/* BLKZEROOUT (linux/fs.h): { start, length } in bytes, whole logical blocks
 * inside the device, are zero on the disk when it returns. LVM clears the start
 * of a new volume with it. */
static int blkdev_zero_range(vfs_file_t *f, block_device_t *bd, const void *ua)
{
    uint64_t r[2], ss = bd->lba_size ? bd->lba_size : BLOCK_SIZE, total = bd->size_blocks * BLOCK_SIZE;
    if ((f->flags & 3) == O_RDONLY) return -EBADF;
    if (bd->ro) { bd->ro_denied++; return -EPERM; }
    if (copy_from_user(r, ua, sizeof r)) return -EFAULT;
    if (r[0] % ss || r[1] % ss || !r[1] || r[0] >= total || r[1] > total - r[0]) return -EINVAL;
    uint8_t *zero = kmalloc(BLKDEV_BULK_BYTES);
    if (!zero) return -ENOMEM;
    memset(zero, 0, BLKDEV_BULK_BYTES);
    int e = 0;
    while (r[1] && !e) {
        uint64_t n = r[1] > BLKDEV_BULK_BYTES ? BLKDEV_BULK_BYTES : r[1];
        e = kloop_should_stop() ? -EINTR :
            block_write(bd, r[0] / BLOCK_SIZE, zero, n / BLOCK_SIZE) ? -EIO : 0;
        r[0] += n;
        r[1] -= n;
    }
    kfree(zero);
    return e ? e : block_flush(bd);
}

static int blkdev_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (!bd) return -EIO;
    void *ua = (void *)(uintptr_t)arg;
    switch (cmd) {
    case BLKROGET: {
        int v = bd->ro ? 1 : 0;
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    /* Linux blkdev_common_ioctl: readahead in 512-byte sectors, kept in pages on
     * the disk (a partition shares its disk's); setting needs CAP_SYS_ADMIN (EACCES) */
    case BLKRAGET: case BLKFRAGET: {
        if (!arg) return -EINVAL;
        block_device_t *rd = bd;
        while (rd->parent) rd = rd->parent;
        long v = (long)((rd->ra_set ? rd->ra_pages : BLK_RA_DEFAULT_PAGES) * BLK_RA_PAGE / 512);
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    case BLKRASET: case BLKFRASET: {
        if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EACCES;
        block_device_t *rd = bd;
        while (rd->parent) rd = rd->parent;
        rd->ra_pages = (unsigned long)((arg * 512) / BLK_RA_PAGE);
        rd->ra_set = 1;
        return 0;
    }
    case BLKGETSIZE: {
        unsigned long v = (unsigned long)bd->size_blocks;
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    case BLKGETSIZE64: {
        uint64_t v = bd->size_blocks * BLOCK_SIZE;
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    case BLKGETDISKSEQ: {
        uint64_t v = (bd->parent ? bd->parent : bd)->diskseq;
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    case BLKZEROOUT:
        return blkdev_zero_range(f, bd, ua);
    case BLKSSZGET: {
        int v = bd->lba_size ? (int)bd->lba_size : BLOCK_SIZE;
        return copy_to_user(ua, &v, sizeof(v)) ? -14 : 0;
    }
    case BLKROSET: {
        int v;
        if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
        if (copy_from_user(&v, ua, sizeof(v))) return -EFAULT;
        if (!v) {
            /* Linux blkdev_roset (block/ioctl.c): any CAP_SYS_ADMIN caller clears the flag.
             * Here only a flag BLKROSET itself set on a writable disk goes; Ranix's own
             * protection stays (EPERM, the nearest Linux has to "not allowed"). */
            if (!bd->ro) return 0;
            if (!bd->ro_user) return -1;
            uint64_t fl = spin_lock_irq(&block_lock);
            bd->ro = 0;
            bd->ro_user = 0;
            ro_set_children(bd, 0);
            spin_unlock_irq(&block_lock, fl);
            return 0;
        }
        /* Setting what is already set changes nothing. Tools write back the value
         * they read (stress-ng, blockdev --setro on a protected disk), and a whole
         * disk that is protected would otherwise take its writable partitions,
         * the root among them, down with it. */
        if (bd->ro) return 0;
        block_protect(bd);
        bd->ro_user = 1;
        return 0;
    }
    case BLKRANIXALLOW: {
        char id[BLK_ID_MAX];
        if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
        /* ranix.safe: what the boot line allowed is all there is, for root too
         * (a USB stick booted on someone else's computer: its disks stay theirs) */
        if (cmdline_has("ranix.safe")) return -1;
        if (strncpy_from_user(id, ua, sizeof(id)) < 0) return -EFAULT;
        id[sizeof(id) - 1] = '\0';
        return block_allow(bd, id);
    }
    }
    int r = scsi_block_ioctl(bd, (f->flags & 3) != O_RDONLY, cmd, arg);
    if (r != -ENOTTY) return r;
    return bd->ioctl ? bd->ioctl(bd, cmd, arg) : -ENOTTY;
}

/* An open node keeps its disk from being handed to other hardware. O_EXCL asks
 * for the disk alone (mkfs, fsck): EBUSY while it is mounted, and no mount
 * until this file is closed. f->priv marks the file that holds the claim. */
static int blkdev_open(vfs_inode_t *inode, vfs_file_t *f, int flags)
{
    block_device_t *bd = inode ? inode->priv : NULL;
    if (!bd) return 0;
    /* a user first, then the look: block_device_retire does it the other way round */
    block_get(bd);
    int r = __atomic_load_n(&bd->gone, __ATOMIC_SEQ_CST) ? -ENXIO : 0;
    if (!r && (flags & O_EXCL)) {
        r = block_excl_claim(bd, f);
        if (!r) f->priv = f;
    }
    if (r) block_put(bd);
    return r;
}

static int blkdev_close(vfs_file_t *f)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (!bd) return 0;
    if (f->priv == f) block_excl_release(bd, f);
    block_put(bd);
    return 0;
}

/* SEEK_END is the end of the disk, as on Linux: mkswap, mkfs and dd size a disk
 * that way, and the node itself has no size. */
static off_t blkdev_seek(vfs_file_t *f, off_t off, int whence)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    off_t new;
    if (whence == 0)      new = off;
    else if (whence == 1) new = f->pos + off;
    else if (whence == 2) new = (off_t)((bd ? bd->size_blocks : 0) * BLOCK_SIZE) + off;
    else return -EINVAL;
    if (new < 0) return -EINVAL;
    f->pos = new;
    return new;
}

static vfs_fops_t blkdev_fops = {
    .open  = blkdev_open,
    .close = blkdev_close,
    .read  = blkdev_read,
    .write = blkdev_write,
    .ioctl = blkdev_ioctl,
    .seek  = blkdev_seek,
};

/* Filesystems write through, so a drive cache flush is what makes data durable.
 * The dirty flag keeps a second fsync, and one on a RAM filesystem, from
 * sending a flush with nothing behind it. */
int block_flush(block_device_t *dev)
{
    if (!dev) return 0;
    while (dev->parent) dev = dev->parent;
    if (!dev->flush) return 0;
    int rc = 0;
    if (dev->ready) dev->ready(dev);
    /* a second caller must not see dirty clear before this flush has finished,
     * and I/O must queue behind it: a drive flush can take long enough to look
     * like a deadlock to anything spinning on the device */
    unsigned psi = psi_enter(PSI_IO);
    mutex_lock(&dev->lock);
    if (dev->dirty) {
        dev->dirty = 0;
        uint64_t t0 = arch_mono_ns();
        if (block_cmd(dev, BIO_FLUSH, 0, NULL, 0) != 0) { dev->dirty = 1; rc = -EIO; }
        else { dev->nr_flushes++; dev->flush_ns += arch_mono_ns() - t0; }
    }
    mutex_unlock(&dev->lock);
    psi_leave(psi);
    return rc;
}

int block_flush_all(void)
{
    int rc = 0;
    for (int i = 0; i < dev_cnt; i++) {
        block_device_t *bd = devices[i];
        if (bd->parent || bd->stacked) continue;
        int r = block_flush(bd);
        if (r && !rc) rc = r;
    }
    return rc;
}

static int blkdev_minor = 0;

/* ── which disks may be written ─────────────────────────────────
 * Default read-only. ranix.disk.rw on the command line is the allow list, comma
 * separated: serial:<drive serial>, gptdisk:<guid>, partuuid:<guid>. These name the
 * disk itself, not the slot it sits in; a device name could be a different disk
 * tomorrow, so none is accepted. "all" is for throwaway test VMs. A partition's
 * entry opens that partition only, the raw disk under it stays protected. */
static char rw_list[CONFIG_CMDLINE_MAX];
static int  rw_list_read;

static int rw_listed(const char *prefix, const char *value)
{
    if (!rw_list_read) {
        rw_list_read = 1;
        if (!cmdline_get("ranix.disk.rw", rw_list, sizeof(rw_list))) rw_list[0] = '\0';
    }
    return idlist_has(rw_list, prefix, value);
}

static int rw_allowed(const block_device_t *dev)
{
    if (rw_listed("serial:", dev->serial))      return 1;
    if (rw_listed("gptdisk:", dev->gpt_disk))   return 1;
    if (rw_listed("partuuid:", dev->part_uuid)) return 1;
    return 0;
}

static void ro_set_children(block_device_t *dev, int ro)
{
    for (int i = 0; i < dev_cnt; i++) {
        block_device_t *c = devices[i];
        for (block_device_t *p = c->parent; p; p = p->parent)
            if (p == dev) { c->ro = ro; break; }
    }
}

void block_copy_serial(char *out, size_t cap, const char *raw, size_t len)
{
    size_t n = 0;
    while (len && (raw[len - 1] == ' ' || !raw[len - 1])) len--;
    while (len && *raw == ' ') { raw++; len--; }
    for (size_t i = 0; i < len && n + 1 < cap; i++) {
        char c = raw[i];
        /* a comma or space would break the allow list syntax */
        out[n++] = (c > ' ' && c < 0x7F && c != ',') ? c : '_';
    }
    out[n] = '\0';
}

void block_guid_text(const uint8_t *g, char *out)
{
    static const char hex[] = "0123456789abcdef";
    /* the first three fields are little-endian, the rest is in byte order */
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[g[order[i]] >> 4];
        out[o++] = hex[g[order[i]] & 15];
    }
    out[o] = '\0';
}

void block_set_gpt_disk(block_device_t *dev, const char *guid)
{
    memcpy(dev->gpt_disk, guid, sizeof(dev->gpt_disk));
    dev->gpt_disk[sizeof(dev->gpt_disk) - 1] = '\0';
    if (dev->ro && rw_allowed(dev)) dev->ro = 0;
}

static int id_put(char *buf, int cap, int n, const char *prefix, const char *value)
{
    if (!value[0]) return n;
    int pl = (int)strlen(prefix), vl = (int)strlen(value);
    if (n + pl + vl + 2 > cap) return n;
    memcpy(buf + n, prefix, (size_t)pl); n += pl;
    memcpy(buf + n, value, (size_t)vl);  n += vl;
    buf[n++] = '\n';
    buf[n] = '\0';
    return n;
}

int block_device_ids(const block_device_t *dev, char *buf, int cap)
{
    int n = 0;
    if (cap) buf[0] = '\0';
    n = id_put(buf, cap, n, "serial:", dev->serial);
    n = id_put(buf, cap, n, "gptdisk:", dev->gpt_disk);
    n = id_put(buf, cap, n, "partuuid:", dev->part_uuid);
    return n;
}

int block_allow(block_device_t *dev, const char *id)
{
    char ids[160];
    int n = block_device_ids(dev, ids, sizeof(ids));
    size_t il = strlen(id);
    if (!il) return -1;
    for (char *p = ids; p < ids + n; ) {
        char *e = p;
        while (*e != '\n') e++;
        if ((size_t)(e - p) == il && !memcmp(p, id, il)) {
            uint64_t f = spin_lock_irq(&block_lock);
            dev->ro = 0;
            dev->ro_user = 0;
            ro_set_children(dev, 0);
            spin_unlock_irq(&block_lock, f);
            kprintf(KERN_WARN "block: %s made writable by explicit command (%s)\n", dev->name, id);
            return 0;
        }
        p = e + 1;
    }
    return -EPERM;   /* not this disk */
}

void block_protect(block_device_t *dev)
{
    uint64_t f = spin_lock_irq(&block_lock);
    dev->ro = 1;
    ro_set_children(dev, 1);
    spin_unlock_irq(&block_lock, f);
}

static int gate_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
    return block_write(dev, lba, buf, count);
}

void block_new_medium(block_device_t *dev)
{
    static uint64_t last;
    __atomic_store_n(&dev->diskseq, __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
}

int block_device_register(block_device_t *dev)
{
    /* Before the device can be seen: protection is on from its first moment. */
    dev->drv_write = dev->write;
    dev->write     = dev->drv_write ? gate_write : NULL;
    dev->ro        = (dev->parent ? dev->parent->ro : 1) && !rw_allowed(dev);
    if (dev->ro && dev->drv_write)
        kprintf(KERN_INFO "block: %s read-only until allowed\n", dev->name);

    /* A cache nobody can drain loses what fsync promised at the next power cut,
     * and nothing says so before that (virtio-blk accepted F_FLUSH and never
     * sent one). */
    if (dev->parent) dev->cache = dev->parent->cache;
    else if (dev->cache == BLOCK_CACHE_UNSAID)
        kprintf(KERN_WARN "block: %s: its driver does not say whether it caches writes\n", dev->name);
    else if (dev->cache == BLOCK_CACHE_BACK && !dev->flush)
        kprintf(KERN_WARN "block: %s caches writes and its driver cannot flush them: fsync is not safe\n",
                dev->name);

    dev->lock     = (mutex_t)MUTEX_INIT;
    dev->born     = ino_serial();
    dev->nr_reads = dev->nr_read_secs = dev->nr_writes = dev->nr_write_secs = dev->read_ns = dev->write_ns = 0;
    dev->nr_flushes = dev->flush_ns = 0;
    if (!dev->parent) block_new_medium(dev);

    /* the number is the device's from here on: its node, st_rdev and
     * /sys/block/NAME/dev, /sys/dev/block/MAJ:MIN all say the same */
    if (!dev->kernel_only && !dev->devno) {
        dev->devno = (uint32_t)((8 << 8) | (blkdev_minor++ & 0xff));
        block_major_name(8, "sd");
    }
    if (!dev->kernel_only)
        devfs_register_device_priv(dev->name, S_IFBLK | 0660, (dev_t)dev->devno,
                                   &blkdev_fops, dev);
    if (dev->can_go) devfs_node_can_go(dev->name);

    uint64_t f = spin_lock_irq(&block_lock);
    if (dev_cnt >= dev_cap) {
        int new_cap = dev_cap ? dev_cap * 2 : BLKDEV_INIT_CAP;
        block_device_t **nb = kmalloc((size_t)new_cap * sizeof(block_device_t *));
        if (!nb) { spin_unlock_irq(&block_lock, f); return -1; }
        /* the old array stays: devices[] is walked without the lock */
        if (devices) memcpy(nb, devices, (size_t)dev_cnt * sizeof(block_device_t *));
        devices = nb;
        dev_cap = new_cap;
    }
    dev->index = dev_cnt;
    devices[dev_cnt++] = dev;
    spin_unlock_irq(&block_lock, f);
    if (dev->scsi && !dev->parent && !dev->kernel_only) scsi_bsg_register(dev);
    sysfs_block_uevent(dev, "add");   /* udevd, if it listens, makes its links */
    return 0;
}

int block_device_retire(block_device_t *dev)
{
    /* an open or a mount counts itself first and looks at gone then, so one of
     * the two sees the other */
    __atomic_store_n(&dev->gone, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&dev->users, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&dev->gone, 0, __ATOMIC_SEQ_CST);
        return -EBUSY;
    }
    if (!dev->kernel_only) devfs_node_leave(dev->name);
    return 0;
}

int block_device_return(block_device_t *dev)
{
    if (!dev->gone) return -EBUSY;
    dev->size_blocks = 0;
    dev->dirty = 0;
    dev->ro_user = 0;
    dev->ra_set = 0;
    dev->io_timeout_fail = 0;
    dev->ro_denied = dev->nr_timeouts = 0;
    dev->nr_reads = dev->nr_read_secs = dev->nr_writes = dev->nr_write_secs = dev->read_ns = dev->write_ns = 0;
    block_new_medium(dev);
    dev->born = ino_serial();
    __atomic_store_n(&dev->gone, 0, __ATOMIC_SEQ_CST);
    if (!dev->kernel_only) devfs_node_return(dev->name, S_IFBLK | 0660);
    sysfs_block_uevent(dev, "add");
    return 0;
}

/* ── devices on devices ─────────────────────────────────────── */

mutex_t block_stack_lock = MUTEX_INIT;

static block_device_t *disk_of(block_device_t *dev)
{
    while (dev->parent) dev = dev->parent;
    return dev;
}

/* Marks, one byte a device: the disks whose storage dev is on */
static int mark_lower(block_device_t *dev, uint8_t *mark)
{
    block_device_t *l;
    int any = 0;
    for (int i = 0; dev->lower && (l = dev->lower(dev, i)); i++) any = mark[disk_of(l)->index] = 1;
    return any;
}

static int stands_on_marked(block_device_t *dev, const uint8_t *mark)
{
    block_device_t *l;
    for (int i = 0; dev->lower && (l = dev->lower(dev, i)); i++) if (mark[disk_of(l)->index]) return 1;
    return 0;
}

/* Layer by layer, so a disk reached in many ways costs no more than one. */
int block_stack_check(block_device_t *top, block_device_t *const *disks, int n)
{
    int cnt = dev_cnt, deep = 1, r = 0;
    uint8_t *mark = kmalloc((size_t)cnt * 2);
    if (!mark) return -ENOMEM;
    uint8_t *next = mark + cnt;
    memset(mark, 0, (size_t)cnt);
    for (int i = 0; i < n; i++) mark[disk_of(disks[i])->index] = 1;
    for (int any = n > 0; any && !r; deep++) {          /* what is below */
        if (mark[top->index]) r = -EINVAL;
        if (deep > BLOCK_STACK_MAX) r = -ELOOP;
        any = 0;
        memset(next, 0, (size_t)cnt);
        for (int i = 0; i < cnt; i++) if (mark[i] && mark_lower(devices[i], next)) any = 1;
        memcpy(mark, next, (size_t)cnt);
    }
    memset(mark, 0, (size_t)cnt);
    mark[top->index] = 1;
    for (int any = 1; any && !r; deep += any) {         /* what is on top already */
        if (deep > BLOCK_STACK_MAX) r = -ELOOP;
        any = 0;
        memset(next, 0, (size_t)cnt);
        for (int i = 0; i < cnt; i++) if (stands_on_marked(devices[i], mark)) any = next[i] = 1;
        memcpy(mark, next, (size_t)cnt);
    }
    kfree(mark);
    return r;
}

typedef struct {
    block_device_t *parent;
    uint64_t        start;
} part_priv_t;

static int part_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
    part_priv_t *p = dev->priv;
    if (lba >= dev->size_blocks || count > dev->size_blocks - lba) return -EIO;
    return block_read(p->parent, p->start + lba, buf, count);
}

/* Reached only through block_write of the partition, whose own flag has passed: an
 * allowed partition of a protected disk writes, and stays inside its bounds. */
static int part_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
    part_priv_t *p = dev->priv;
    if (lba >= dev->size_blocks || count > dev->size_blocks - lba) return -EIO;   /* the neighbour may be another OS */
    return block_write_through(p->parent, p->start + lba, buf, count);
}

/* The boot's scan of every disk and the USB driver's scan of a stick it had
 * just attached met on the same stick: both found no sda1 yet and both
 * registered one, so /dev had two and sda2 got the number 8:3. One scan at a
 * time; the later one finds the slices by name and only refreshes them. */
static mutex_t part_probe_lock = MUTEX_INIT;

int block_probe_partitions(block_device_t *dev)
{
    mutex_lock(&part_probe_lock);
    int r = gpt_probe(dev) == 0 ? 0 : mbr_probe(dev);
    mutex_unlock(&part_probe_lock);
    return r;
}

/* What the table says about a partition, into pd: before it is registered, so
 * that the allow list (ranix.disk.rw=partuuid:) is asked with its identity. */
static void part_set_info(block_device_t *pd, const block_part_info_t *info)
{
    memset(pd->part_name, 0, sizeof(pd->part_name));
    memset(pd->part_type, 0, sizeof(pd->part_type));
    pd->part_uuid[0] = '\0';
    if (!info) return;
    for (int n = 0; info->name && info->name[n] && n < BLOCK_PART_NAME_MAX; n++) pd->part_name[n] = info->name[n];
    if (info->type_guid) memcpy(pd->part_type, info->type_guid, sizeof(pd->part_type));
    if (info->part_guid) block_guid_text(info->part_guid, pd->part_uuid);
    else if (info->part_uuid) memcpy(pd->part_uuid, info->part_uuid, strlen(info->part_uuid) + 1);
}

/* The name a partition had before it took Linux's (sata0p0, nvme0n1p0: counted
 * from 0 in the order found, before: how many its disk has already), for root=
 * of an older boot entry. */
static void part_old_name(block_device_t *pd, const block_device_t *parent, int linux_style, int before)
{
    const char *disk = parent->alias[0] ? parent->alias : linux_style ? "" : parent->name;
    int a = 0;
    if (!disk[0]) return;
    while (disk[a] && a < (int)sizeof(pd->alias) - 5) { pd->alias[a] = disk[a]; a++; }
    pd->alias[a++] = 'p';
    if (before >= 100) { pd->alias[0] = '\0'; return; }
    if (before >= 10) pd->alias[a++] = (char)('0' + before / 10);
    pd->alias[a++] = (char)('0' + before % 10);
    pd->alias[a] = '\0';
}

block_device_t *block_partition_add(block_device_t *parent, uint64_t start_lba,
                                    uint64_t nr_sectors, int part_no,
                                    const block_part_info_t *info)
{
    /* Linux's names, which udev's rules, fstabs and people use: the number is
     * the partition's place in the table (sda1 and sda5 with nothing between),
     * after a 'p' when the disk's own name ends in a digit (nvme0n1p1). */
    char nm[32];
    int n = 0;
    while (parent->name[n] && n < 27) { nm[n] = parent->name[n]; n++; }
    int linux_style = n > 0 && (nm[n - 1] < '0' || nm[n - 1] > '9');
    if (!linux_style) nm[n++] = 'p';
    if (part_no >= 100) nm[n++] = (char)('0' + part_no / 100 % 10);
    if (part_no >= 10)  nm[n++] = (char)('0' + part_no / 10 % 10);
    nm[n++] = (char)('0' + part_no % 10);
    nm[n]   = '\0';

    /* Probed again (a hot-plug disk given new media): the same name keeps its
     * device, node and index, and takes the new extent. */
    block_device_t *pd = NULL;
    int before = 0;
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; i < dev_cnt && !pd; i++) {
        if (devices[i]->parent != parent) continue;
        before++;
        if (strcmp(devices[i]->name, nm) == 0) pd = devices[i];
    }
    if (pd) {
        part_priv_t *op = pd->priv;
        op->start = start_lba;
        pd->part_start = start_lba;
        pd->lba_size = parent->lba_size;
        pd->cache = parent->cache;
        memcpy(pd->gpt_disk, parent->gpt_disk, sizeof(pd->gpt_disk));
        part_set_info(pd, info);
        pd->ro = parent->ro && !rw_allowed(pd);
        pd->dirty = 0;
        pd->nr_reads = pd->nr_read_secs = pd->nr_writes = pd->nr_write_secs = pd->read_ns = pd->write_ns = 0;
        pd->nr_flushes = pd->flush_ns = 0;
        pd->size_blocks = nr_sectors;          /* last: until here it read as empty */
        spin_unlock_irq(&block_lock, f);
        return pd;
    }
    spin_unlock_irq(&block_lock, f);

    part_priv_t *pp = kmalloc(sizeof(*pp));
    pd = kmalloc(sizeof(*pd));
    if (!pp || !pd) { kfree(pp); kfree(pd); return NULL; }

    pp->parent = parent;
    pp->start  = start_lba;

    memset(pd, 0, sizeof(*pd));
    memcpy(pd->name, nm, sizeof(nm));
    part_old_name(pd, parent, linux_style, before);

    pd->size_blocks = nr_sectors;
    pd->read        = part_read;
    pd->write       = part_write;
    pd->priv        = pp;
    pd->parent      = parent;
    pd->part_no     = part_no;
    pd->part_start  = start_lba;
    pd->lba_size    = parent->lba_size;
    memcpy(pd->gpt_disk, parent->gpt_disk, sizeof(pd->gpt_disk));
    part_set_info(pd, info);
    pd->kernel_only = info && info->kernel_only;

    if (block_device_register(pd) != 0) { kfree(pp); kfree(pd); return NULL; }
    return pd;
}

int block_is_device(const void *p)
{
    int found = 0;
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; i < dev_cnt && !found; i++) found = devices[i] == p;
    spin_unlock_irq(&block_lock, f);
    return found;
}

void block_get(block_device_t *dev)
{
    for (block_device_t *b = dev; b; b = b->parent)
        __atomic_add_fetch(&b->users, 1, __ATOMIC_SEQ_CST);
}

/* The last user of a device, or of the last of its parts in use, is gone when a
 * node is closed and also when a mount ends: the driver hears of both here. */
void block_put(block_device_t *dev)
{
    for (block_device_t *b = dev; b; b = b->parent)
        if (!__atomic_sub_fetch(&b->users, 1, __ATOMIC_SEQ_CST) && b->last_close) b->last_close(b);
}

/* ── claims: mounted filesystems against exclusive openers ── */

static int ancestors_hold(const block_device_t *dev, int fs)
{
    for (const block_device_t *a = dev->parent; a; a = a->parent)
        if (a->excl || (fs && a->fs_holds)) return 1;
    return 0;
}

static void fs_count(block_device_t *dev, int delta)
{
    dev->fs_holds += delta;
    for (block_device_t *a = dev->parent; a; a = a->parent) a->sub_fs += delta;
}

int block_fs_claim(block_device_t *dev)
{
    block_get(dev);
    uint64_t f = spin_lock_irq(&block_lock);
    int ok = !dev->excl && !dev->sub_excl && !ancestors_hold(dev, 0) &&
             !__atomic_load_n(&dev->gone, __ATOMIC_SEQ_CST);
    if (ok) fs_count(dev, 1);
    spin_unlock_irq(&block_lock, f);
    if (!ok) block_put(dev);
    return ok ? 0 : -EBUSY;
}

void block_fs_get(block_device_t *dev)
{
    uint64_t f = spin_lock_irq(&block_lock);
    fs_count(dev, 1);
    spin_unlock_irq(&block_lock, f);
    block_get(dev);
}

void block_fs_put(block_device_t *dev)
{
    uint64_t f = spin_lock_irq(&block_lock);
    if (dev->fs_holds > 0) fs_count(dev, -1);
    spin_unlock_irq(&block_lock, f);
    block_put(dev);
}

int block_excl_claim(block_device_t *dev, const void *holder)
{
    uint64_t f = spin_lock_irq(&block_lock);
    int ok = !dev->excl && !dev->fs_holds && !dev->sub_fs && !dev->sub_excl && !ancestors_hold(dev, 1);
    if (ok) {
        dev->excl = holder;
        for (block_device_t *a = dev->parent; a; a = a->parent) a->sub_excl++;
    }
    spin_unlock_irq(&block_lock, f);
    return ok ? 0 : -EBUSY;
}

void block_excl_release(block_device_t *dev, const void *holder)
{
    uint64_t f = spin_lock_irq(&block_lock);
    if (dev->excl == holder) {
        dev->excl = NULL;
        for (block_device_t *a = dev->parent; a; a = a->parent) a->sub_excl--;
    }
    spin_unlock_irq(&block_lock, f);
}

int block_hold(block_device_t *dev, const void *holder)
{
    block_get(dev);
    int r = __atomic_load_n(&dev->gone, __ATOMIC_SEQ_CST) ? -ENXIO : 0;
    if (!r) {
        uint64_t f = spin_lock_irq(&block_lock);
        int again = dev->excl == holder;
        if (again) dev->excl_n++;
        spin_unlock_irq(&block_lock, f);
        if (!again) r = block_excl_claim(dev, holder);
    }
    if (r) block_put(dev);
    return r;
}

void block_let_go(block_device_t *dev, const void *holder)
{
    uint64_t f = spin_lock_irq(&block_lock);
    int more = dev->excl == holder && dev->excl_n > 0;
    if (more) dev->excl_n--;
    spin_unlock_irq(&block_lock, f);
    if (!more) block_excl_release(dev, holder);
    block_put(dev);
}

void block_device_rebind(block_device_t *dev)
{
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; i < dev_cnt; i++) {
        block_device_t *c = devices[i];
        if (c->parent != dev) continue;
        c->size_blocks = 0;   /* gone until the probe finds it again */
        c->born = ino_serial();
    }
    dev->gpt_disk[0] = '\0';
    dev->part_uuid[0] = '\0';
    dev->dirty = 0;
    dev->nr_reads = dev->nr_read_secs = dev->nr_writes = dev->nr_write_secs = dev->read_ns = dev->write_ns = 0;
    dev->nr_flushes = dev->flush_ns = 0;
    if (!dev->parent) block_new_medium(dev);
    dev->ro = !rw_allowed(dev);
    spin_unlock_irq(&block_lock, f);
}

block_device_t *block_device_find(const char *name)
{
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; i < dev_cnt; i++) {
        if (!devices[i]->gone && strcmp(devices[i]->name, name) == 0) {
            spin_unlock_irq(&block_lock, f);
            return devices[i];
        }
    }
    spin_unlock_irq(&block_lock, f);
    return NULL;
}

block_device_t *block_device_find_part(const char *label)
{
    if (!label || !label[0]) return NULL;
    uint64_t f = spin_lock_irq(&block_lock);
    block_device_t *found = NULL;
    for (int i = 0; i < dev_cnt && !found; i++)
        if (strcmp(devices[i]->part_name, label) == 0) found = devices[i];
    spin_unlock_irq(&block_lock, f);
    return found;
}

block_device_t *block_device_by_devno(uint32_t devno)
{
    block_device_t *found = NULL;
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; devno && i < dev_cnt && !found; i++)
        if (devices[i]->devno == devno && !devices[i]->gone && !devices[i]->kernel_only) found = devices[i];
    spin_unlock_irq(&block_lock, f);
    return found;
}

block_device_t *block_device_at(const char *path, int *err)
{
    vfs_stat_t st;
    *err = -ENOENT;
    if (!path[0] || vfs_stat(path, &st) != 0) return NULL;
    *err = -ENOTBLK;
    if (!S_ISBLK(st.mode)) return NULL;
    *err = -ENXIO;
    return block_device_by_devno((uint32_t)st.rdev);
}

#define BLOCK_MAJORS 16
static struct { unsigned major; const char *name; } majors[BLOCK_MAJORS];
static int nr_majors;

void block_major_name(unsigned major, const char *name)
{
    uint64_t f = spin_lock_irq(&block_lock);
    int i = 0;
    while (i < nr_majors && majors[i].major < major) i++;
    if (nr_majors < BLOCK_MAJORS && (i == nr_majors || majors[i].major != major)) {
        for (int k = nr_majors++; k > i; k--) majors[k] = majors[k - 1];
        majors[i].major = major;
        majors[i].name = name;
    }
    spin_unlock_irq(&block_lock, f);
}

const char *block_major_get(int i, unsigned *major)
{
    if (i < 0 || i >= nr_majors) return NULL;
    *major = majors[i].major;
    return majors[i].name;
}

int block_device_count(void)
{
    return dev_cnt;
}

block_device_t *block_device_get(int index)
{
    if (index < 0 || index >= dev_cnt) return NULL;
    return devices[index];
}

static int sd_next;   /* under block_lock: names are never given twice, a USB slot keeps its own */

void block_sd_name(char *out, size_t cap)
{
    uint64_t f = spin_lock_irq(&block_lock);
    int i = sd_next++;
    spin_unlock_irq(&block_lock, f);
    rootspec_sd_letters(i, out, cap);
}

/* Linux's name for dev: "vda", "sdb2", "nvme0n1p1", "mmcblk0p2". A whole disk
 * is lettered by its place among the disks of its family, in the order they
 * were found, as Linux names them in probe order. */
void block_linux_name(const block_device_t *dev, char *out, size_t cap)
{
    const block_device_t *disk = dev->parent ? dev->parent : dev;
    int cls = rootspec_disk_class(disk->name), index = 0;
    uint64_t f = spin_lock_irq(&block_lock);
    for (int i = 0; i < dev_cnt && devices[i] != disk; i++)
        if (!devices[i]->parent && rootspec_disk_class(devices[i]->name) == cls) index++;
    spin_unlock_irq(&block_lock, f);
    char dn[32];
    rootspec_linux_disk(disk->name, index, dn, sizeof dn);
    if (dev->parent) rootspec_linux_part(dn, dev->part_no, out, cap);
    else rootspec_linux_disk(disk->name, index, out, cap);
}

/* The device root= named holds the system: the command line that names it is
 * the owner's decision, as ranix.disk.rw is, so it takes writes whether it is
 * mounted ro or rw (a distribution mounts / read-only, checks it and remounts
 * it read-write). Only this device: its disk and the disk's other partitions
 * keep their protection. */
void block_root_writable(block_device_t *dev)
{
    if (!dev->ro || !dev->drv_write) return;
    uint64_t f = spin_lock_irq(&block_lock);
    dev->ro = 0;
    dev->ro_user = 0;
    spin_unlock_irq(&block_lock, f);
    kprintf(KERN_INFO "block: %s writable as the root device (root=)\n", dev->name);
}
