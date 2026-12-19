/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/scsi.h>
#include <kernel/block.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/vfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>
#include <kernel/capabilities.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/time.h>

/*
 * SG_IO: user space sends one SCSI command to a disk and gets the data, the
 * SCSI status and the sense bytes back. smartctl, hdparm, udev's ata_id and
 * scsi_id, sg3_utils and lsblk's helpers all talk to disks this way.
 *
 * Two forms, as on Linux:
 *   - version 3 (struct sg_io_hdr, interface_id 'S') on the disk node /dev/sdX;
 *   - version 4 (struct sg_io_v4, guard 'Q') on /dev/bsg/H:C:T:L.
 * Each form is refused on the other's node with EINVAL, as Linux does.
 *
 * Who may send what is Linux's rule (scsi_cmd_allowed): CAP_SYS_RAWIO may send
 * anything; otherwise a command must be on the read-safe list, or on the
 * write-safe list with the node open for writing. Others are EPERM. On a
 * partition the SCSI ioctls need CAP_SYS_RAWIO and then reach the whole disk.
 */

#define SG_IO                     0x2285
#define SG_GET_VERSION_NUM        0x2282
#define SG_EMULATED_HOST          0x2203
#define SCSI_IOCTL_GET_IDLUN      0x5382
#define SCSI_IOCTL_GET_BUS_NUMBER 0x5386

#define SG_VERSION_NUM   30527   /* what Linux's block layer reports (sg 3.5.27) */
#define SG_DXFER_NONE        (-1)
#define SG_DXFER_TO_DEV      (-2)
#define SG_DXFER_FROM_DEV    (-3)
#define SG_DXFER_TO_FROM_DEV (-4)
#define SG_INFO_CHECK    0x1
#define DRIVER_SENSE     0x08
#define SG_MAX_CDB       32      /* Linux's struct scsi_cmnd keeps 32 bytes */
#define SG_IOV_MAX       1024    /* UIO_MAXIOV */
#define BSG_MAJOR        253

struct sg_io_hdr {
    int32_t  interface_id;
    int32_t  dxfer_direction;
    uint8_t  cmd_len;
    uint8_t  mx_sb_len;
    uint16_t iovec_count;
    uint32_t dxfer_len;
    uint64_t dxferp;
    uint64_t cmdp;
    uint64_t sbp;
    uint32_t timeout;
    uint32_t flags;
    int32_t  pack_id;
    uint32_t pad0;
    uint64_t usr_ptr;
    uint8_t  status;
    uint8_t  masked_status;
    uint8_t  msg_status;
    uint8_t  sb_len_wr;
    uint16_t host_status;
    uint16_t driver_status;
    int32_t  resid;
    uint32_t duration;
    uint32_t info;
    uint32_t pad1;
};
_Static_assert(sizeof(struct sg_io_hdr) == 88, "sg_io_hdr is 88 bytes on 64-bit Linux");

struct sg_io_v4 {
    int32_t  guard;
    uint32_t protocol;
    uint32_t subprotocol;
    uint32_t request_len;
    uint64_t request;
    uint64_t request_tag;
    uint32_t request_attr;
    uint32_t request_priority;
    uint32_t request_extra;
    uint32_t max_response_len;
    uint64_t response;
    uint32_t dout_iovec_count;
    uint32_t dout_xfer_len;
    uint32_t din_iovec_count;
    uint32_t din_xfer_len;
    uint64_t dout_xferp;
    uint64_t din_xferp;
    uint32_t timeout;
    uint32_t flags;
    uint64_t usr_ptr;
    uint32_t spare_in;
    uint32_t driver_status;
    uint32_t transport_status;
    uint32_t device_status;
    uint32_t retry_delay;
    uint32_t info;
    uint32_t duration;
    uint32_t response_len;
    int32_t  din_resid;
    int32_t  dout_resid;
    uint64_t generated_tag;
    uint32_t spare_out;
    uint32_t padding;
};
_Static_assert(sizeof(struct sg_io_v4) == 160, "sg_io_v4 is 160 bytes");

struct sg_iovec { uint64_t base; uint64_t len; };

/* Linux's default command filter: what an unprivileged opener may send. The
 * read list is commands that only report; the write list changes the medium
 * or its settings and so also wants the node open for writing. Several are
 * MMC (optical drive) commands, kept so the rule is the same for every disk. */
static const uint8_t sg_read_safe[] = {
    0x00, 0x03, 0x08, 0x28, 0xA8, 0x88, 0x3C, 0x37, 0x25, 0x3E, 0x12, 0x1A,
    0x5A, 0x4D, 0x1B, 0x2F, 0x8F, 0xA0, 0x9E, 0x1C, 0xA3, 0x5C, 0xBC, 0x45,
    0x47, 0x48, 0x4B, 0xBE, 0xB9, 0x51, 0xAD, 0x44, 0x52, 0x42, 0x43, 0xA4,
    0xBA, 0x46, 0x23, 0x4A, 0xAC, 0x2B, 0x4E,
};
static const uint8_t sg_write_safe[] = {
    0x0A, 0x2A, 0x2E, 0xAA, 0xAE, 0x8A, 0x3F, 0xEA, 0x41, 0x93, 0x19, 0x55,
    0x15, 0x4C, 0xA1, 0x5B, 0x35, 0x04, 0x58, 0x53, 0xBF, 0xA2, 0xA3, 0x54,
    0x5D, 0xBB, 0x1E, 0xA6, 0xB6, 0xA7,
};

static int op_in(const uint8_t *set, size_t n, uint8_t op)
{
    for (size_t i = 0; i < n; i++)
        if (set[i] == op) return 1;
    return 0;
}

static int sg_cmd_allowed(uint8_t op, int write_open)
{
    if (capable_task(task_current(), CAP_SYS_RAWIO)) return 1;
    if (op_in(sg_read_safe, sizeof sg_read_safe, op)) return 1;
    return write_open && op_in(sg_write_safe, sizeof sg_write_safe, op);
}

void scsi_sense_fixed(scsi_req_t *rq, uint8_t key, uint8_t asc, uint8_t ascq)
{
    memset(rq->sense, 0, 18);
    rq->sense[0] = 0x70;     /* current error, fixed format */
    rq->sense[2] = key;
    rq->sense[7] = 10;       /* additional length */
    rq->sense[12] = asc;
    rq->sense[13] = ascq;
    rq->sense_len = 18;
    rq->status = SAM_CHECK_CONDITION;
}

/* The disk a SCSI ioctl on bd reaches, or NULL with *err set. */
static block_device_t *sg_target(block_device_t *bd, int *err)
{
    block_device_t *d = bd;
    while (d->parent) d = d->parent;
    if (!d->scsi) { *err = -ENOTTY; return NULL; }
    if (d != bd && !capable_task(task_current(), CAP_SYS_RAWIO)) { *err = -ENOTTY; return NULL; }
    return d;
}

/* Run one command: copy the CDB in, check it, call the hook. buf/len are the
 * kernel side of the data. 0 with rq filled, or a negative errno. */
static int sg_run(block_device_t *d, int write_open, uint64_t ucdb, uint32_t cdb_len,
                  scsi_req_t *rq, uint8_t *cdb)
{
    if (cdb_len == 0 || cdb_len > SG_MAX_CDB) return -EINVAL;
    if (copy_from_user(cdb, (void *)(uintptr_t)ucdb, cdb_len)) return -EFAULT;
    if (!sg_cmd_allowed(cdb[0], write_open)) return -EPERM;
    rq->cdb = cdb;
    rq->cdb_len = (int)cdb_len;
    rq->resid = 0;
    rq->status = SAM_GOOD;
    rq->sense_len = 0;
    if (d->scsi(d, rq) < 0) return -EIO;
    if (rq->resid > rq->len) rq->resid = rq->len;
    return 0;
}

/* Copy the user's data in (flat or a list of pieces), or out after the command. */
static int sg_copy(uint8_t *buf, uint32_t len, uint64_t uptr, struct sg_iovec *iov, int niov, int out)
{
    if (!iov) {
        void *u = (void *)(uintptr_t)uptr;
        return (out ? copy_to_user(u, buf, len) : copy_from_user(buf, u, len)) ? -EFAULT : 0;
    }
    for (int i = 0; i < niov && len; i++) {
        uint32_t n = iov[i].len < len ? (uint32_t)iov[i].len : len;
        void *u = (void *)(uintptr_t)iov[i].base;
        if (out ? copy_to_user(u, buf, n) : copy_from_user(buf, u, n)) return -EFAULT;
        buf += n; len -= n;
    }
    return 0;
}

/* A v3 request's scatter list; *len becomes the smaller of dxfer_len and the
 * list's total, as Linux truncates the iterator to dxfer_len. */
static struct sg_iovec *sg_iov_get(const struct sg_io_hdr *h, uint32_t *len, int *err)
{
    if (h->iovec_count > SG_IOV_MAX) { *err = -EINVAL; return NULL; }
    struct sg_iovec *iov = kmalloc(h->iovec_count * sizeof *iov);
    if (!iov) { *err = -ENOMEM; return NULL; }
    if (copy_from_user(iov, (void *)(uintptr_t)h->dxferp, h->iovec_count * sizeof *iov)) {
        kfree(iov); *err = -EFAULT; return NULL;
    }
    uint64_t total = 0;
    for (int i = 0; i < h->iovec_count; i++) total += iov[i].len;
    if (total < *len) *len = (uint32_t)total;
    return iov;
}

static int sg_io_v3(block_device_t *d, int write_open, void *ua)
{
    struct sg_io_hdr h;
    if (copy_from_user(&h, ua, sizeof h)) return -EFAULT;
    if (h.interface_id != 'S') return -EINVAL;
    uint32_t len = h.dxfer_len;
    if (d->scsi_max_bytes && len > d->scsi_max_bytes) return -EIO;
    int dir = SCSI_DIR_NONE;
    if (len) {
        switch (h.dxfer_direction) {
        case SG_DXFER_TO_DEV:      dir = SCSI_DIR_OUT; break;
        case SG_DXFER_FROM_DEV:
        case SG_DXFER_TO_FROM_DEV: dir = SCSI_DIR_IN; break;
        default: return -EINVAL;
        }
    }
    int err = 0;
    struct sg_iovec *iov = NULL;
    if (len && h.iovec_count && !(iov = sg_iov_get(&h, &len, &err))) return err;

    scsi_req_t *rq = kmalloc(sizeof *rq);
    uint8_t *buf = len ? kmalloc(len) : NULL;
    if (!rq || (len && !buf)) { err = -ENOMEM; goto out; }
    rq->buf = buf;
    rq->len = len;
    rq->dir = dir;
    rq->timeout_ms = h.timeout;
    /* TO_FROM_DEV: the old sg driver's indirect I/O filled the buffer first */
    if (len && h.dxfer_direction != SG_DXFER_FROM_DEV &&
        (err = sg_copy(buf, len, h.dxferp, iov, h.iovec_count, 0)) != 0) goto out;

    uint8_t cdb[SG_MAX_CDB];
    uint64_t t0 = mono_ns();
    if ((err = sg_run(d, write_open, h.cmdp, h.cmd_len, rq, cdb)) != 0) goto out;
    h.duration = (uint32_t)((mono_ns() - t0) / 1000000);
    if (dir == SCSI_DIR_IN && (err = sg_copy(buf, len - rq->resid, h.dxferp, iov, h.iovec_count, 1)) != 0)
        goto out;

    h.status = rq->status;
    h.masked_status = (rq->status >> 1) & 0x7f;
    h.msg_status = 0;
    h.host_status = 0;
    h.driver_status = rq->status == SAM_CHECK_CONDITION ? DRIVER_SENSE : 0;
    h.info = (h.masked_status || h.host_status || h.driver_status) ? SG_INFO_CHECK : 0;
    h.resid = (int32_t)rq->resid;
    h.sb_len_wr = 0;
    if (rq->sense_len && h.sbp && h.mx_sb_len) {
        uint32_t n = (uint32_t)rq->sense_len < h.mx_sb_len ? (uint32_t)rq->sense_len : h.mx_sb_len;
        if (copy_to_user((void *)(uintptr_t)h.sbp, rq->sense, n)) { err = -EFAULT; goto out; }
        h.sb_len_wr = (uint8_t)n;
    }
    if (copy_to_user(ua, &h, sizeof h)) err = -EFAULT;
out:
    kfree(buf);
    kfree(rq);
    kfree(iov);
    return err;
}

static int sg_io_v4(block_device_t *d, int write_open, void *ua)
{
    struct sg_io_v4 h;
    if (copy_from_user(&h, ua, sizeof h)) return -EFAULT;
    if (h.guard != 'Q' || h.protocol != 0 || h.subprotocol != 0) return -EINVAL;
    /* Linux's bsg dropped bidirectional commands */
    if (h.dout_xfer_len && h.din_xfer_len) return -EOPNOTSUPP;
    uint32_t len = h.dout_xfer_len ? h.dout_xfer_len : h.din_xfer_len;
    uint64_t uptr = h.dout_xfer_len ? h.dout_xferp : h.din_xferp;
    if (d->scsi_max_bytes && len > d->scsi_max_bytes) return -EIO;

    int err = 0;
    scsi_req_t *rq = kmalloc(sizeof *rq);
    uint8_t *buf = len ? kmalloc(len) : NULL;
    if (!rq || (len && !buf)) { err = -ENOMEM; goto out; }
    rq->buf = buf;
    rq->len = len;
    rq->dir = !len ? SCSI_DIR_NONE : h.dout_xfer_len ? SCSI_DIR_OUT : SCSI_DIR_IN;
    rq->timeout_ms = h.timeout;
    if (rq->dir == SCSI_DIR_OUT && (err = sg_copy(buf, len, uptr, NULL, 0, 0)) != 0) goto out;

    uint8_t cdb[SG_MAX_CDB];
    uint64_t t0 = mono_ns();
    if ((err = sg_run(d, write_open, h.request, h.request_len, rq, cdb)) != 0) goto out;
    h.duration = (uint32_t)((mono_ns() - t0) / 1000000);
    if (rq->dir == SCSI_DIR_IN && (err = sg_copy(buf, len - rq->resid, uptr, NULL, 0, 1)) != 0) goto out;

    h.device_status = rq->status;
    h.transport_status = 0;
    h.driver_status = rq->status == SAM_CHECK_CONDITION ? DRIVER_SENSE : 0;
    h.info = (h.device_status || h.driver_status) ? SG_INFO_CHECK : 0;
    h.din_resid = rq->dir == SCSI_DIR_IN ? (int32_t)rq->resid : 0;
    h.dout_resid = rq->dir == SCSI_DIR_OUT ? (int32_t)rq->resid : 0;
    h.response_len = 0;
    if (rq->sense_len && h.response && h.max_response_len) {
        uint32_t n = (uint32_t)rq->sense_len < h.max_response_len ? (uint32_t)rq->sense_len : h.max_response_len;
        if (copy_to_user((void *)(uintptr_t)h.response, rq->sense, n)) { err = -EFAULT; goto out; }
        h.response_len = n;
    }
    if (copy_to_user(ua, &h, sizeof h)) err = -EFAULT;
out:
    kfree(buf);
    kfree(rq);
    return err;
}

/* The ioctls a disk node and its bsg node share; v4 picks the SG_IO form. */
static int sg_ioctl(block_device_t *d, int write_open, uint32_t cmd, uint64_t arg, int v4)
{
    void *ua = (void *)(uintptr_t)arg;
    switch (cmd) {
    case SG_IO:
        return v4 ? sg_io_v4(d, write_open, ua) : sg_io_v3(d, write_open, ua);
    case SG_GET_VERSION_NUM: {
        int v = SG_VERSION_NUM;
        return copy_to_user(ua, &v, sizeof v) ? -EFAULT : 0;
    }
    case SG_EMULATED_HOST: {
        int v = 1;   /* the block layer, not a real sg host adapter */
        return copy_to_user(ua, &v, sizeof v) ? -EFAULT : 0;
    }
    case SCSI_IOCTL_GET_IDLUN: {
        /* dev_id: target, lun << 8, channel << 16, host << 24; then the host's id */
        int32_t v[2];
        v[0] = (int32_t)(d->scsi_hctl[2] | (d->scsi_hctl[3] << 8) | (d->scsi_hctl[1] << 16) |
                         ((uint32_t)d->scsi_hctl[0] << 24));
        v[1] = d->scsi_hctl[0];
        return copy_to_user(ua, v, sizeof v) ? -EFAULT : 0;
    }
    case SCSI_IOCTL_GET_BUS_NUMBER: {
        int v = d->scsi_hctl[0];
        return copy_to_user(ua, &v, sizeof v) ? -EFAULT : 0;
    }
    }
    return -ENOTTY;
}

int scsi_block_ioctl(block_device_t *bd, int write_open, uint32_t cmd, uint64_t arg)
{
    if (cmd != SG_IO && cmd != SG_GET_VERSION_NUM && cmd != SG_EMULATED_HOST &&
        cmd != SCSI_IOCTL_GET_IDLUN && cmd != SCSI_IOCTL_GET_BUS_NUMBER)
        return -ENOTTY;
    int err = 0;
    block_device_t *d = sg_target(bd, &err);
    if (!d) return err;
    return sg_ioctl(d, write_open, cmd, arg, 0);
}

/* /dev/bsg/H:C:T:L: root only (0600), as Linux makes it */
static int bsg_open(vfs_inode_t *inode, vfs_file_t *f, int flags)
{
    (void)f; (void)flags;
    if (inode && inode->priv) block_get(inode->priv);
    return 0;
}

static int bsg_close(vfs_file_t *f)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (bd) block_put(bd);
    return 0;
}

static int bsg_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
    block_device_t *bd = f->inode ? f->inode->priv : NULL;
    if (!bd || !bd->scsi) return -ENXIO;
    return sg_ioctl(bd, (f->flags & 3) != O_RDONLY, cmd, arg, 1);
}

static vfs_fops_t bsg_fops = {
    .open  = bsg_open,
    .close = bsg_close,
    .ioctl = bsg_ioctl,
};

static unsigned bsg_minor;

void scsi_bsg_register(block_device_t *bd)
{
    char *name = kmalloc(32);   /* devfs keeps the pointer: the name lives as long as the node */
    if (!name) return;
    char *p = name;
    memcpy(p, "bsg/", 4); p += 4;
    for (int i = 0; i < 4; i++) {
        unsigned v = bd->scsi_hctl[i];
        char t[4]; int n = 0;
        do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (n) *p++ = t[--n];
        *p++ = i < 3 ? ':' : '\0';
    }
    devfs_register_device_priv(name, S_IFCHR | 0600, (dev_t)((BSG_MAJOR << 8) | (bsg_minor++ & 0xff)),
                               &bsg_fops, bd);
}
