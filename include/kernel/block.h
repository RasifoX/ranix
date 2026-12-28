/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef BLOCK_H
#define BLOCK_H

#include <uapi/types.h>
#include <kernel/sync.h>

struct scsi_req;

#define BLOCK_SIZE 512
#define BLOCK_PART_NAME_MAX 36   /* GPT entry name, in UTF-16 code units */

/* Whether a completed write may still sit in the device's own volatile cache:
 * every driver says it before it registers (block.c warns about one that does
 * not). The queue/write_cache file shows it, as Linux's. */
enum { BLOCK_CACHE_UNSAID, BLOCK_CACHE_THROUGH, BLOCK_CACHE_BACK };

/* A driver's own files in its device's directory (/sys/block/zram0/disksize),
 * beside the ones every disk has. A file is written whole, the newline of a
 * shell's echo included. */
struct block_device;
typedef struct block_attr {
    const char *name;
    uint32_t    mode;   /* permission bits; without show or store the file takes no read or no write */
    int       (*show)(struct block_device *dev, char *buf, int cap);              /* length or -errno */
    int       (*store)(struct block_device *dev, const char *val, size_t len);    /* 0 or -errno */
} block_attr_t;
#define BLOCK_ATTR_MAX 24
#define BLOCK_STACK_MAX 10   /* devices on each other, the disk at the bottom counted */

typedef struct block_device {
    char     name[32];
    char     alias[16];   /* the name Ranix gave it before Linux's (sata0, ata1, usb0, sata0p2): root= still finds it */
    uint64_t size_blocks;

    int (*read)(struct block_device *dev, uint64_t block, void *buf, uint64_t count);
    /* After registration this is the guarded entry, so even a direct call meets the
     * read-only flag. The driver's own routine moves to drv_write, private to block.c. */
    int (*write)(struct block_device *dev, uint64_t block, const void *buf, uint64_t count);
    int (*drv_write)(struct block_device *dev, uint64_t block, const void *buf, uint64_t count);
    int (*flush)(struct block_device *dev);   /* completed writes to stable storage; NULL: they already are */
    uint8_t cache;                            /* BLOCK_CACHE_*; a partition has its disk's */
    uint8_t stacked;                          /* its storage is on other devices (loop, dm): flush may
                                               * take the locks of a filesystem there, or wait for them */
    /* The i-th device its storage is on, a disk or a partition; NULL past the
     * last. The same one may come twice. NULL hook: it is a disk itself. */
    struct block_device *(*lower)(struct block_device *dev, int i);
    uint8_t lists_lower;                      /* sysfs shows them: slaves/ here, holders/ there */
    /* Called before the device's lock is waited for: may sleep until the device
     * takes requests (a suspended mapped disk); NULL: it always does */
    void (*ready)(struct block_device *dev);
    /* After a command timed out: bring the link and the device back (ahci:
     * COMRESET, as libata EH), so block.c can send it again; NULL: none */
    int (*recover)(struct block_device *dev);
    volatile int io_timeout_fail;             /* sysfs io-timeout-fail: commands left to time out on purpose */
    uint64_t nr_timeouts;                     /* commands that timed out, each try counted */
    volatile int dirty;                       /* writes since the last flush */

    void *priv;

    /* Write protection. Every disk starts read-only unless ranix.disk.rw names it. */
    volatile int ro;
    volatile int ro_user;                     /* ro was set by BLKROSET on a writable disk: BLKROSET 0 may clear it */
    unsigned long ra_pages;                   /* BLKRASET readahead, in pages; valid when ra_set */
    int         ra_set;                       /* else the Linux default (VM_READAHEAD_PAGES) */
    uint64_t    ro_denied;                  /* writes refused since boot */
    struct block_device *parent;              /* the disk of a partition, else NULL */
    int         part_no;                      /* a partition's number from 1 (Linux "partition": its
                                               * table slot), else 0 */
    uint64_t    part_start;                   /* a partition's first block on its disk */
    uint32_t     lba_size;                    /* device logical block, 0 meaning 512 */
    char         serial[48];                  /* drive serial, empty if unknown */
    char         gpt_disk[37];                /* GPT disk GUID, lower case */
    char         part_uuid[37];               /* GPT partition GUID, lower case */

    char    part_name[BLOCK_PART_NAME_MAX + 1];   /* GPT label, empty if none */
    uint8_t part_type[16];                        /* GPT type GUID */
    int     kernel_only;                          /* no device node, not mountable */
    uint32_t devno;                               /* (major << 8) | minor of its node; 0: sd's 8 */
    /* driver ioctls past the generic block ones (loop's LOOP_*); -ENOTTY if not its */
    int    (*ioctl)(struct block_device *dev, uint32_t cmd, uint64_t arg);
    void   (*last_close)(struct block_device *dev);   /* its last user gone (block_put); may sleep */
    /* SCSI commands from SG_IO (kernel/scsi_sg.c); NULL: the disk takes none. A
     * partition has no hook of its own: SG_IO there reaches its disk's. */
    int    (*scsi)(struct block_device *dev, struct scsi_req *rq);
    uint32_t scsi_max_bytes;                  /* largest data transfer the hook takes */
    uint8_t  scsi_hctl[4];                    /* host, channel, target, lun, as Linux numbers them */
    /* Where the disk sits in /sys/devices, set by its driver: 1 + (bus << 8 |
     * dev << 3 | fn) of the PCI function it is on (0: none, the disk is in
     * /sys/devices/virtual/block), and the directories between that function and
     * the disk's own, as Linux names them ("ata1/host0/target0:0:0/0:0:0:0/block",
     * "nvme/nvme0"). */
    int      sysfs_pci;
    char     sysfs_dir[64];
    const block_attr_t *attrs;   /* the driver's own files, ended by one with no name; NULL: none */
    const char *attr_dir;        /* the directory they are in ("dm"); NULL: the device's own */
    int      index;              /* its place in the device list (block_device_get) */
    volatile int gone;           /* retired: no node, not listed, not found, not opened */
    uint8_t  removable;   /* the medium comes out and the drive stays (a card reader, SCSI's RMB) */
    uint8_t  can_go;      /* its driver retires it (block_device_retire) */
    uint8_t  no_part;     /* takes no partitions: zram */
    uint8_t  no_scan;     /* could, but is not looked at for any: a loop device without LO_FLAGS_PARTSCAN */
    uint64_t born;        /* ino_serial when it came under its name, this time: its sysfs directory's number */
    uint64_t diskseq;     /* a disk's, new with every medium: block_new_medium */

    /* the drivers carry per-device scratch state and no internal locking, so all
     * access funnels through block_read/block_write which serialize on this.
     * Task context only: a drive cache flush holds it for as long as it takes. */
    mutex_t    lock;
    uint64_t   nr_reads;     /* device read transfers issued */
    uint64_t   nr_read_secs; /* sectors moved by those transfers */
    uint64_t   nr_writes;     /* device write transfers issued */
    uint64_t   nr_write_secs; /* sectors written by those transfers */
    uint64_t   nr_flushes;
    uint64_t   read_ns, write_ns, flush_ns; /* time spent in the driver; the device lock
                                   * serializes transfers, so their sum is busy time */

    /* Mounts and open device nodes. A partition counts on its disk too, so a disk
     * at zero has nothing of it in use: a hot-plug driver may then give the
     * registered device to new hardware instead of registering another. */
    volatile int users;

    /* Who has the device for itself (block_claim), as Linux's bd_holder: the
     * filesystems mounted from it, or one exclusive opener (O_EXCL on the node,
     * as mkfs and fsck do). The two shut each other out, and a claim on a
     * partition or on its disk shuts out the other kind on the whole chain.
     * Under block.c's lock. */
    const void *excl;        /* the exclusive opener here, NULL if none */
    int         excl_n;      /* how many times it holds the device (block_hold) */
    int         fs_holds;    /* filesystem holds here: mounts and their open files */
    int         sub_excl;    /* exclusive openers on partitions of this disk */
    int         sub_fs;      /* filesystem holds on partitions of this disk */
} block_device_t;

int  block_device_register(block_device_t *dev);
/* A device that can go (a mapped disk) leaves /dev, /sys and every lookup:
 * -EBUSY while it has users. The struct stays its driver's to keep, never to
 * free: whoever found it before still points at it, and is refused. The same
 * struct comes back as another disk with block_device_return (0 or -errno). */
int  block_device_retire(block_device_t *dev);
int  block_device_return(block_device_t *dev);
/* Another disk stands behind dev from here on (a loop device's file, a stick put
 * back): it gets the next sequence number, which is never used twice. So whoever
 * kept only the name can tell that it is no longer the same disk. */
void block_new_medium(block_device_t *dev);
int  block_is_device(const void *p);
#define BLOCK_STAT_FIELDS 17
void block_stat(const block_device_t *dev, uint64_t f[BLOCK_STAT_FIELDS]);   /* as /sys/block/.../stat and /proc/diskstats have them */
void block_get(block_device_t *dev);
/* A filesystem's hold on its device: block_fs_claim when it is mounted (-EBUSY
 * while an exclusive opener has it), block_fs_get for each further holder of an
 * already mounted one (a namespace copy, a bind, a file open on it), block_fs_put
 * for each. They count as block_get/block_put users too. */
int  block_fs_claim(block_device_t *dev);
void block_fs_get(block_device_t *dev);
void block_fs_put(block_device_t *dev);
/* The node opened with O_EXCL: holder has the device alone until released;
 * -EBUSY while a filesystem or another exclusive opener has it. */
int  block_excl_claim(block_device_t *dev, const void *holder);
void block_excl_release(block_device_t *dev, const void *holder);
/* A driver takes dev as storage for a device of its own: a user of it, and its
 * exclusive one. The same holder may take it again; as many block_let_go. */
int  block_hold(block_device_t *dev, const void *holder);
void block_let_go(block_device_t *dev, const void *holder);
/* May top's storage be on the n disks? -EINVAL when one of them is top or
 * stands on it, -ELOOP when more than BLOCK_STACK_MAX would be on each other: a
 * request runs on one kernel stack through all of them. block_stack_lock is held
 * from before this until top's lower hook shows them. */
extern mutex_t block_stack_lock;
int  block_stack_check(block_device_t *top, block_device_t *const *disks, int n);
void block_put(block_device_t *dev);    /* task context, no spinlock held: the last one calls last_close */
/* A registered disk now stands for other media: its partitions empty until probed
 * again, its protection back as for a new disk. The caller has set name, size,
 * serial and lba_size. */
void block_device_rebind(block_device_t *dev);

/* Serialized, counted device I/O. Filesystems and the cache must go through
 * these rather than dev->read/dev->write directly. */
int  block_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count);
int  block_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count);
/* The same past dev's own read-only flag: only for a device whose sectors are
 * dev's (a partition, a mapped disk) and whose own flag has passed. */
int  block_write_through(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count);
/* Completed writes to dev (a disk, or a partition: its disk) made durable. What a
 * filesystem or an fsync wants: another disk's cache, or its failure, is none of
 * its business. */
int  block_flush(block_device_t *dev);
/* The same for every disk; first error wins. sync(2), shutdown. A stacked device
 * is left out, as the caller may hold the locks of the filesystem below it. */
int  block_flush_all(void);

typedef struct {
    const char    *name;        /* NUL-terminated GPT label */
    const uint8_t *type_guid;   /* 16 bytes; NULL in an MBR */
    const uint8_t *part_guid;   /* 16 bytes, on-disk order; NULL in an MBR */
    const char    *part_uuid;   /* MBR: the PARTUUID as text, NULL when the disk has no signature */
    int            kernel_only;
} block_part_info_t;

/* A drive's serial from its identify data: space padded, trimmed here. */
void block_copy_serial(char *out, size_t cap, const char *raw, size_t len);
/* Text form of a GUID as stored on disk (first three fields little-endian). */
void block_guid_text(const uint8_t *g, char *out);
/* The GPT disk GUID of dev is known: record it and honour the allow list. */
void block_set_gpt_disk(block_device_t *dev, const char *guid);
/* Newline-separated identities the allow list and the allow command accept. */
int  block_device_ids(const block_device_t *dev, char *buf, int cap);
/* Lift or set protection. block_allow needs one of dev's identities in full. */
int  block_allow(block_device_t *dev, const char *id);
void block_protect(block_device_t *dev);

/* Register a partition slice of parent under Linux's name for partition part_no
 * (from 1, its place in the table): sda1, sda5, nvme0n1p2. Reads and writes are
 * offset by start_lba. Shared by the MBR and GPT probers; info may be NULL. */
block_device_t *block_partition_add(block_device_t *parent, uint64_t start_lba,
                                    uint64_t nr_sectors, int part_no,
                                    const block_part_info_t *info);
/* Numbers for slices that are in no table (mount -o offset=): past every number
 * a table can give, so such a slice never takes a real partition's name. */
#define BLOCK_SLICE_NO 600

/* Read dev's partition table, GPT first (it wins over a protective or hybrid
 * MBR), else the MBR. One scan at a time: 0 when partitions were found. */
int block_probe_partitions(block_device_t *dev);

/* Loop devices (drivers/block/loop.c) */
void loop_init(void);
int  loop_owns(block_device_t *dev);
int  loop_backing_file(block_device_t *dev, char *buf, size_t cap);   /* 0: not bound */
enum { LOOP_ATTR_BACKING, LOOP_ATTR_OFFSET, LOOP_ATTR_SIZELIMIT, LOOP_ATTR_AUTOCLEAR,
       LOOP_ATTR_PARTSCAN, LOOP_ATTR_DIO };
int  loop_attr(block_device_t *dev, int which, char *buf, size_t cap);   /* length, -1: no such file */

/* A device event (uevent) for b, e.g. "add" when it is registered; kernel/fs/sysfs.c */
void sysfs_block_uevent(block_device_t *b, const char *action);
/* ... with keys of the driver's own before the device's, "KEY=VALUE\n" each */
void sysfs_block_uevent_env(block_device_t *b, const char *action, const char *own);

/* The major numbers of block devices with their drivers' names (/proc/devices) */
void block_major_name(unsigned major, const char *name);
const char *block_major_get(int i, unsigned *major);   /* ascending; NULL past the last */

block_device_t *block_device_find(const char *name);
block_device_t *block_device_by_devno(uint32_t devno);   /* (major << 8) | minor */
/* The device behind the node at path, links followed. NULL, and *err what
 * Linux's lookup_bdev says: ENOENT, ENOTBLK, or ENXIO for a number nobody has. */
block_device_t *block_device_at(const char *path, int *err);
/* Linux's name for dev ("vda1", "sda", "nvme0n1p2"), as root= and fstab say it */
void block_linux_name(const block_device_t *dev, char *out, size_t cap);
/* The next SCSI-family disk name, as Linux's sd driver gives them in probe
 * order to SATA, PATA and USB disks alike: "sda", "sdb", ..., "sdaa". */
void block_sd_name(char *out, size_t cap);
/* The root device takes writes (kernel/rootfs.c; root= named it) */
void block_root_writable(block_device_t *dev);
block_device_t *block_device_find_part(const char *label);   /* by GPT label */

/* A driver waiting for its device: 0 once done(arg) holds, -ETIMEDOUT after
 * timeout_ns. A quick answer is caught by a short spin; past that, where the
 * caller may sleep (a task, IRQs on, no spinlock), it sleeps in steps growing
 * to 2 ms, so the CPU runs other work and takes its ticks, and under a
 * hypervisor the host's device emulation gets the CPU it needs. */
int block_wait(int (*done)(void *arg), void *arg, uint64_t timeout_ns);
/* The same, looking without a sleep for spin_ns while nobody else wants the CPU: a device's usual answer should come within it */
int block_wait_spin(int (*done)(void *arg), void *arg, uint64_t timeout_ns, uint64_t spin_ns);
int  block_device_count(void);
block_device_t *block_device_get(int index);

#endif
