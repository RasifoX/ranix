/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef VFS_H
#define VFS_H

#include <uapi/types.h>
#include <kernel/sync.h>
#include <kernel/config.h>
#include <kernel/time.h>   /* ranix_walltime for timestamps */

/* ── mode bits ───────────────────────────────────────────── */
/* most pages one fops->mmap_pages call takes: a fault-around window */
#define FS_MAP_PAGES_MAX 16

#define S_IFREG  0x8000
#define S_IFDIR  0x4000
#define S_IFCHR  0x2000
#define S_IFBLK  0x6000
#define S_IFIFO  0x1000
#define S_IFLNK  0xA000
#define S_IFSOCK 0xC000
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000
#define S_IWGRP  00020
#define S_IXGRP  00010
#define S_IWOTH  00002

#define S_ISREG(m)  (((m) & 0xF000) == S_IFREG)
#define S_ISDIR(m)  (((m) & 0xF000) == S_IFDIR)
#define S_ISCHR(m)  (((m) & 0xF000) == S_IFCHR)
#define S_ISBLK(m)  (((m) & 0xF000) == S_IFBLK)
#define S_ISFIFO(m) (((m) & 0xF000) == S_IFIFO)
#define S_ISLNK(m)  (((m) & 0xF000) == S_IFLNK)
#define S_ISSOCK(m) (((m) & 0xF000) == S_IFSOCK)

/* open(2) flags: the arch's ABI values (asm/fcntl.h) where they differ from
 * the generic ones below (Linux asm-generic/fcntl.h) */
#include <asm/fcntl.h>
#ifndef O_RDONLY
#define O_RDONLY    0x0
#endif
#ifndef O_WRONLY
#define O_WRONLY    0x1
#endif
#ifndef O_RDWR
#define O_RDWR      0x2
#endif
#ifndef O_CREAT
#define O_CREAT     0x40
#endif
#ifndef O_EXCL
#define O_EXCL      0x80
#endif
#ifndef O_NOCTTY
#define O_NOCTTY    0x100
#endif
#ifndef O_TRUNC
#define O_TRUNC     0x200
#endif
#ifndef O_APPEND
#define O_APPEND    0x400
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK  0x800
#endif
#ifndef O_DSYNC
#define O_DSYNC     0x1000     /* each write is on stable storage before it returns */
#endif
#ifndef O_SYNC
#define O_SYNC      0x101000   /* the same with all metadata; contains O_DSYNC on every Linux ABI */
#endif
#ifndef O_DIRECT
#define O_DIRECT    0x10000   /* the generic (aarch64) value; pipes: packet mode */
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x4000
#endif
#ifndef O_TMPFILE_FLAG
#define O_TMPFILE_FLAG 0x400000   /* Linux's __O_TMPFILE (020000000); O_TMPFILE is it | O_DIRECTORY */
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW  0x8000
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC   0x80000
#endif
/* What an open acts on and is then done with: the open file does not keep them,
 * so F_GETFL and /proc/PID/fdinfo never show them, whichever call opened it.
 * O_CLOEXEC is the descriptor's, kept in its table. */
#define O_OPEN_ONLY (O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_CLOEXEC)
/* f_flags of an anonymous-inode file (eventfd, timerfd, signalfd, epoll,
 * inotify): Linux opens them O_RDWR, plus O_NONBLOCK if asked. */
#define anon_file_flags(fl) (O_RDWR | ((fl) & O_NONBLOCK))
#ifndef O_ASYNC
#define O_ASYNC     0x2000     /* FASYNC: SIGIO when I/O is possible */
#endif
#ifndef O_NOATIME
#define O_NOATIME   0x40000    /* 01000000: the same on x86, arm, riscv and mips */
#endif
#ifndef O_PATH
#define O_PATH      0x200000   /* 010000000: names a file, opens nothing (same on every Linux ABI) */
#define O_KEXEC     0x40000000 /* kernel only (Linux __FMODE_EXEC): execve's open, checked for
                                * execute, not read, so an execute-only file runs; vfs_open drops it */
#endif

/* *at() flags — arch-generic in the Linux uapi (asm-generic/fcntl.h) */
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x0100
#define AT_EACCESS          0x0200
#define AT_REMOVEDIR        0x0200
#define AT_SYMLINK_FOLLOW   0x0400
#define AT_EMPTY_PATH       0x1000

#define SEEK_SET   0
#define SEEK_CUR   1
#define SEEK_END   2
#define SEEK_DATA  3
#define SEEK_HOLE  4

/* ── mount flags (subset of the Linux MS_* ABI) ──────────── */
/* A filesystem's device number inside the kernel, as Linux's MKDEV (20 bits
 * of minor): a disk-backed one has its disk's major and minor, any other
 * major 0 and a minor of its own. sdev_encode is the dev_t userspace sees
 * (new_encode_dev): st_dev, ustat, LOOP_GET_STATUS64's lo_device. */
#define SDEV_MKDEV(ma, mi) (((uint32_t)(ma) << 20) | ((uint32_t)(mi) & 0xfffff))
static inline uint32_t sdev_major(uint32_t s) { return s >> 20; }
static inline uint32_t sdev_minor(uint32_t s) { return s & 0xfffff; }
static inline uint64_t sdev_encode(uint32_t s)
{
	uint64_t ma = sdev_major(s), mi = sdev_minor(s);
	return (mi & 0xff) | (ma << 8) | ((mi & ~0xffULL) << 12);
}
static inline uint32_t sdev_decode(uint64_t dev)   /* new_decode_dev */
{
	return SDEV_MKDEV((dev & 0xfff00) >> 8, (dev & 0xff) | ((dev >> 12) & 0xfff00));
}

#define MS_RDONLY  0x0001
#define MS_NOSUID  0x0002
#define MS_NODEV   0x0004
#define MS_NOEXEC  0x0008
#define MS_REMOUNT 0x0020
#define MS_BIND    0x1000
#define MS_MOVE    0x2000
#define MS_NOSYMFOLLOW 0x0100   /* a symlink on it is not followed: ELOOP */
#define MS_NOATIME     0x0400
#define MS_NODIRATIME  0x0800
#define MS_RELATIME    (1UL << 21)
#define MS_STRICTATIME (1UL << 24)
#define MS_ATIME_MASK  (MS_NOATIME | MS_NODIRATIME | MS_RELATIME | MS_STRICTATIME)
/* what a mount keeps of mount(2)'s flags, as Linux's mnt_flags: relatime
 * unless noatime or strictatime is asked for (a mount made inside the kernel,
 * with neither, is relatime too: see vfs_file_accessed) */
#define MS_KEPT (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOSYMFOLLOW | MS_NOATIME | MS_NODIRATIME | MS_STRICTATIME)
static inline unsigned long mnt_flags_of(unsigned long flags)
{
	if (flags & MS_STRICTATIME) flags &= ~(unsigned long)MS_NOATIME;   /* asked for both: every access counts */
	return (flags & MS_KEPT) | ((flags & (MS_NOATIME | MS_STRICTATIME)) ? 0 : MS_RELATIME);
}
#define MS_SILENT  0x8000
#define MS_REC     0x4000
#define MS_UNBINDABLE (1UL << 17)
#define MS_PRIVATE    (1UL << 18)
#define MS_SLAVE      (1UL << 19)
#define MS_SHARED     (1UL << 20)
#define MS_NOUSER     (1UL << 31)   /* the kernel's own mounts: refused from a program */
#define MS_MGC_VAL    0xC0ED0000UL
#define MS_MGC_MSK    0xFFFF0000UL
#define MS_PROPAGATION (MS_UNBINDABLE | MS_PRIVATE | MS_SLAVE | MS_SHARED)

struct vfs_inode;
struct vfs_fileattr;
struct vfs_iattr;
struct vfs_file;
struct vfs_dentry;

/* ── directory entry for readdir ─────────────────────────── */
typedef struct {
    uint64_t ino;
    char     name[256];
    mode_t   mode;
    uint32_t next_off; /* opaque cursor for next readdir call */
} vfs_dirent_t;

/* ── file stat ───────────────────────────────────────────── */
typedef struct {
    uint64_t ino;
    mode_t   mode;
    uint32_t nlink;
    uid_t    uid;
    gid_t    gid;
    uint64_t size;
    dev_t    rdev;
    int64_t  atime, mtime, ctime;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
    uint32_t sdev;           /* the filesystem it is on (SDEV_MKDEV form), set by the VFS; 0 unknown */
    uint64_t blocks;         /* 512-byte units the file holds, when blocks_known */
    uint8_t  blocks_known;   /* else st_blocks is derived from the size (vfs_stat_blocks) */
    uint8_t  unlinked;       /* no name left (open after unlink, O_TMPFILE): st_nlink is 0 */
    uint8_t  rmdir_own;      /* a directory whose filesystem decides if rmdir may take it (inode's) */
    uint8_t  has_acl;        /* mode is not all: vfs_inode_permission has to be asked */
    uint32_t blksize;        /* st_blksize: the filesystem's block (Linux i_blkbits); 0: 4096 */
    uint64_t attributes;     /* statx STATX_ATTR_* the file has, and those its filesystem can report */
    uint64_t attributes_mask;
    uint32_t generation;     /* the inode's generation (ext4 i_generation): a file handle names
                              * ino and generation, so a reused inode number is not the old file */
} vfs_stat_t;

/* ── filesystem statistics (statfs) ──────────────────────── */
typedef struct {
    uint32_t bsize;     /* block size in bytes */
    uint64_t blocks;    /* total data blocks */
    uint64_t bfree;     /* free blocks */
    uint64_t bavail;    /* free blocks available to unprivileged users */
    uint64_t files;     /* total inodes */
    uint64_t ffree;     /* free inodes */
    uint32_t namelen;   /* max filename length */
} vfs_statfs_t;

/* ── inode operations (directory / metadata) ─────────────── */
typedef struct {
    struct vfs_inode *(*lookup)(struct vfs_inode *dir, const char *name);
    int               (*create)(struct vfs_inode *dir, const char *name, mode_t mode);
    int               (*mkdir)(struct vfs_inode *dir, const char *name, mode_t mode);
    int               (*mknod)(struct vfs_inode *dir, const char *name, mode_t mode, dev_t dev);
    int               (*unlink)(struct vfs_inode *dir, const char *name);
    /* unlink (want_dir 0) or rmdir (1) with the name's kind checked under the
     * filesystem's own lock, as Linux's separate ops: a name that turned into a
     * directory is EISDIR, into a file ENOTDIR, never removed. NULL: unlink,
     * after the VFS's own (earlier, unlocked) check */
    int               (*remove)(struct vfs_inode *dir, const char *name, int want_dir);
    int               (*readdir)(struct vfs_inode *dir, uint32_t idx, vfs_dirent_t *out);
    int               (*stat)(struct vfs_inode *inode, vfs_stat_t *out);
    int               (*rename)(struct vfs_inode *old_dir, const char *old_name,
                                struct vfs_inode *new_dir, const char *new_name);
    /* renameat2's flags, done in one step under the filesystem's own lock:
     * VFS_RENAME_NOREPLACE (EEXIST if the new name is there) or
     * VFS_RENAME_EXCHANGE (the two names swap). None: those flags are EINVAL. */
    int               (*rename2)(struct vfs_inode *old_dir, const char *old_name,
                                 struct vfs_inode *new_dir, const char *new_name, unsigned flags);
    int               (*readlink)(struct vfs_inode *inode, char *buf, size_t bufsize);
    int               (*symlink)(struct vfs_inode *dir, const char *name, const char *target);
    int               (*truncate)(struct vfs_inode *inode, off_t len);
    int               (*link)(struct vfs_inode *dir, const char *name, struct vfs_inode *target);
    /* O_TMPFILE: a regular file with no name (nlink 0) on dir's filesystem; none: EOPNOTSUPP */
    int               (*tmpfile)(struct vfs_inode *dir, mode_t mode, struct vfs_inode **out);   /* held, as create_open's */
    /* O_CREAT's create, handing back the new file already held as if open, so
     * an unlink before the open finishes leaves it orphaned, not freed (Linux:
     * the opener holds the inode from create), and what another task has made
     * under the name by then is not taken for it. create_release drops that hold
     * once the open is installed or has failed; without one it is a count in
     * open_refs. NULL: create, then lookup. */
    int               (*create_open)(struct vfs_inode *dir, const char *name, mode_t mode, struct vfs_inode **out);
    void              (*create_release)(struct vfs_inode *inode);
    int               (*statfs)(struct vfs_inode *inode, vfs_statfs_t *out);
    /* May the caller do mask (FS_MAY_*) here, where the filesystem decides and not the mode:
     * 0, -errno, or 1 for "as the mode says". Asked under vfs_lock: does not sleep. */
    int               (*permission)(struct vfs_inode *in, int mask);
    /* The lock its renames take turns by, where an answer may be long in coming or never
     * come (FUSE): the one of all others is not to wait for it. NULL: that one. */
    struct rename_turn *(*rename_turn)(struct vfs_inode *dir);
    int               (*fsync)(struct vfs_inode *in, int how);   /* what was written to in, a file or directory, on stable storage: VFS_SYNC_* */
    int               (*revalidate)(struct vfs_inode *inode); /* may_go: 1 while its name still names it. No sleep, vfs_lock held */
    void              (*evict)(struct vfs_inode *inode); /* free a deferred-unlink inode at last close */
    int               (*setattr)(struct vfs_inode *in, const struct vfs_iattr *a);  /* NULL: in-core edit only */
    /* Extended attributes a filesystem keeps itself: one's value, all names (each with
     * its NUL); size 0 asks for the length. setattr stores them (ATTR_XATTR_SET and
     * _REMOVE). NULL: they are on the inode's in-core list. */
    ssize_t           (*getxattr)(struct vfs_inode *in, const char *name, void *val, size_t size);
    ssize_t           (*listxattr)(struct vfs_inode *in, char *list, size_t size);
    /* chattr flags (Linux fileattr): get fills *fa (flags in FS_*_FL, mask = the bits this
     * inode takes); set stores fa->flags, already checked against mask and permissions */
    int               (*fileattr_get)(struct vfs_inode *in, struct vfs_fileattr *fa);
    int               (*fileattr_set)(struct vfs_inode *in, const struct vfs_fileattr *fa);
    /* EPERM if name in dir may not go (immutable, append-only, swap file; Linux
     * may_delete), read under the filesystem's own lock: a filesystem whose lookup
     * hands back its live inode unreferenced (tmpfs) must answer here, since a
     * concurrent unlink can free that inode as soon as lookup returns. NULL: the
     * VFS asks lookup, which is safe only for one that returns a copy (ext2). */
    int               (*may_delete)(struct vfs_inode *dir, const char *name);
    void              (*release)(struct vfs_inode *in); /* this in-core copy is being freed; may run under vfs_lock */
    struct vfs_file  *(*link_file)(struct vfs_inode *link); /* a link to an open file (procfs fd/N):
                                    * that file, pinned (fput), NULL: by its text, or VFS_LINK_NOWHERE:
                                    * the caller has no way there (ENOENT) */
#define VFS_LINK_NOWHERE ((struct vfs_file *)1)
    int               (*same)(struct vfs_inode *a, struct vfs_inode *b); /* two lookups' directories: 1 if
                                    * they are one. No sleep, vfs_lock held. NULL: by their numbers */
    int               spellings;   /* a file goes by several names here (any case; FAT's short
                                    * ones): a change of one is waited for by all in the directory */
} vfs_iops_t;

/* A metadata change. Every chmod, chown, utimens and xattr write comes through
 * vfs_inode_setattr, so a filesystem sees them all at one hook. */
#define ATTR_MODE         0x01
#define ATTR_UID          0x02
#define ATTR_GID          0x04
#define ATTR_ATIME        0x08
#define ATTR_MTIME        0x10
#define ATTR_CTIME        0x20
#define ATTR_XATTR_SET    0x40
#define ATTR_XATTR_REMOVE 0x80

/* Linux inode->i_flags: what the VFS enforces for chattr +i / +a / +A */
#define S_IMMUTABLE 0x08
#define S_APPEND    0x10
#define S_NOATIME   0x20
#define IS_IMMUTABLE(in) (((in)->i_flags & S_IMMUTABLE) != 0)
#define IS_APPEND(in)    (((in)->i_flags & S_APPEND) != 0)
#define IS_NOATIME(in)   (((in)->i_flags & S_NOATIME) != 0)

/* FS_IOC_GETFLAGS bits (uapi linux/fs.h) */
#define FS_IMMUTABLE_FL    0x00000010
#define FS_APPEND_FL       0x00000020
#define FS_NODUMP_FL       0x00000040
#define FS_NOATIME_FL      0x00000080

typedef struct vfs_fileattr {
    uint32_t flags;   /* FS_*_FL */
    uint32_t mask;    /* get: the bits the filesystem supports (others: EOPNOTSUPP on set) */
} vfs_fileattr_t;

/* i_flags from a filesystem's FS_*_FL bits (Linux ext4_set_inode_flags) */
static inline uint32_t vfs_iflags_from_fl(uint32_t fl)
{
    return ((fl & FS_IMMUTABLE_FL) ? S_IMMUTABLE : 0) | ((fl & FS_APPEND_FL) ? S_APPEND : 0) |
           ((fl & FS_NOATIME_FL) ? S_NOATIME : 0);
}

/* FS_IOC_GETFLAGS/SETFLAGS and FS_IOC_FSGETXATTR/FSSETXATTR on a file whose
 * filesystem has fileattr ops; -ENOTTY for any other command or filesystem */
int vfs_fileattr_ioctl(struct vfs_file *f, uint32_t cmd, uint64_t arg);

/* One run of a file's blocks on its device, for FS_IOC_FIEMAP (bytes; flags are
 * Linux's FIEMAP_EXTENT_*) */
typedef struct {
    uint64_t logical, physical, length;
    uint32_t flags;
} vfs_extent_t;

typedef struct vfs_iattr {
    uint32_t    valid;      /* ATTR_* */
    mode_t      mode;       /* permission bits only */
    uid_t       uid;
    gid_t       gid;
    int64_t     atime, mtime, ctime;
    uint32_t    atime_nsec, mtime_nsec, ctime_nsec;
    const char *xname;
    const void *xval;
    size_t      xlen;
    int         xflags;
} vfs_iattr_t;

/* ── file operations (open fd) ───────────────────────────── */
typedef struct {
    int     (*open)(struct vfs_inode *inode, struct vfs_file *file, int flags);
    ssize_t (*read)(struct vfs_file *file, void *buf, size_t len);
    ssize_t (*write)(struct vfs_file *file, const void *buf, size_t len);
    int     (*ioctl)(struct vfs_file *file, uint32_t cmd, uint64_t arg);
    off_t   (*seek)(struct vfs_file *file, off_t off, int whence);
    int     (*close)(struct vfs_file *file);
    /* An O_PATH open of a regular file, which open/close never see: a
     * filesystem that frees a removed file at its last open counts it here,
     * so the file outlives its name while the descriptor lives (Linux's
     * O_PATH holds the inode: fexecve/execveat of it). Optional. */
    int     (*path_hold)(struct vfs_inode *inode, struct vfs_file *file, int flags);
    int     (*path_release)(struct vfs_file *file);
    int     (*poll)(struct vfs_file *file); /* what it is ready for now, POLL* bits; none: always ready */
    /* the head that is told when that changes (kernel/poll.h). It lives as long as
     * the open file. None: the file shares poll_unnamed and is looked at again every
     * 100 ms. */
    struct poll_src *(*poll_src)(struct vfs_file *file);
    /* a terminal's, for tty as process->ctty holds it: the device number stat
     * shows and the foreground process group; called with sched_lock held */
    void    (*ctty_info)(void *tty, uint32_t *dev, pid_t *fg);
    int     (*punch_hole)(struct vfs_inode *in, uint64_t off, uint64_t len);   /* fallocate PUNCH_HOLE */
    int     (*fallocate)(struct vfs_inode *in, int mode, uint64_t off, uint64_t len);   /* fallocate mode 0 / KEEP_SIZE: real space or an error; none: EOPNOTSUPP */
    off_t   (*seek_data)(struct vfs_inode *in, off_t off, int hole);   /* SEEK_DATA (0) / SEEK_HOLE (1); none: the whole file is data */
    uint64_t (*alloc_bytes)(struct vfs_inode *in);   /* bytes of storage the file holds (st_blocks); none: its size */
    uint64_t (*mmap)(struct vfs_file *file, off_t off); /* returns physical address */
    /* the same with room for page 0 and a reason: 0 and *pa, or -errno
     * (/dev/mem: the interrupt table is at 0, a refusal is EPERM) */
    int      (*mmap_pa)(struct vfs_file *file, off_t off, uint64_t *pa);
    int      mmap_keep_pages; /* kernel owns the pages: unmap must not free them */
    int mmap_wc;      /* map write-combining: a framebuffer */
    int mmap_uncached; /* with mmap_page and mmap_keep_pages: device registers */
    int write_record; /* not 0: the most bytes of one; one write is one record (/dev/kmsg): writev hands it all
                       * the pieces at once, as Linux's write_iter, not one each */
    int no_poll;      /* no poll method on Linux either: epoll_ctl ADD is EPERM (file_can_poll false) */
    int takes_async;  /* O_ASYNC can be set on it: a pipe, socket, terminal, input device
                       * (on Linux: has a fasync method). Elsewhere FIOASYNC is ENOTTY and
                       * F_SETFL ignores the flag */
    int      mmap_mode;      /* a file without a path whose open mode still says what a shared
                              * mapping may do (a card's buffer, a dma-buf) */
    int      mmap_cacheable; /* 1: mmap() backing is normal write-back RAM owned by the inode
                              *    (ramfs/tmpfs/hugetlbfs) — map cacheable + NOFREE so a per-mapping
                              *    unmap never frees the file's buffer. 0: device memory, map NOCACHE.
                              *    RAM mapped NOCACHE while the kernel's direct map holds it write-back
                              *    is two memory types on one page: real hardware may machine-check. */
    /* A writable mapping reaching `end` makes the file that long first (hugetlbfs,
     * as Linux's hugetlbfs_file_mmap). 0, or -errno to refuse the mapping. */
    int (*mmap_extend)(struct vfs_file *file, uint64_t end);
    /* Asked before any mapping of [off, off + len) is made, by a file whose
     * offsets mean something each (a sound stream's ring and its two pages): 0,
     * VFS_MAP_NOWRITE for one that only reads, now and after any mprotect, or
     * -errno to refuse it. rd and wr: what the mapping is to allow. */
#define VFS_MAP_NOWRITE 1
    int (*mmap_check)(struct vfs_file *file, uint64_t off, uint64_t len, int rd, int wr);
    /* Mappings of this file go in units of this many bytes (a power of two, a
     * hugetlbfs page): the offset and a MAP_FIXED address must be multiples of
     * it (EINVAL), the length is rounded up to it, the address chosen is one.
     * 0: the page size. */
    uint64_t mmap_align;
    /* Optional, for a file whose offsets name things of their own (a graphics
     * card's buffers): the file to map in its place, at the same offsets, with a
     * reference for the caller. NULL with *err 0: map this one; else -errno. The
     * mapping and every copy of it hold that file, so the thing stays while it is
     * mapped, whatever is closed before. */
    struct vfs_file *(*mmap_file)(struct vfs_file *file, uint64_t off, int *err);
    /* Page of the file at off with one reference for the mapping, for shared and
     * private maps alike; a private one is mapped read-only and copied on write.
     * shared_write: stores through the mapping must reach the file. */
    uint64_t (*mmap_page)(struct vfs_file *file, off_t off, int shared_write);
    /* A file that several vfs_inodes stand for (hard links, a name looked up anew): map_gen
     * goes up on each. Is any of them mapped? Those with the same fops and priv are one file. */
    int (*maps_changed)(struct vfs_inode *in);
    int mmap_ask_write; /* with mmap_page: a page given without shared_write takes no store
                         * through a shared mapping, which asks for it again (a hole's
                         * zeros; a page the file does not look to for stores) */
    /* Optional, for a read-only window (fault-around): the pages at offs[0..n)
     * that are in memory now, a reference each in phys[i] as mmap_page gives,
     * 0 where the caller must ask mmap_page. Never reads. Returns how many it
     * gave. n is at most FS_MAP_PAGES_MAX. */
    int (*mmap_pages)(struct vfs_file *file, const off_t *offs, int n, uint64_t *phys);
    /* Is the page of the file at off in memory now (mincore on a mapping that has
     * not touched it)? 1 yes, 2 yes and not written back yet (cachestat's
     * nr_dirty), 0 no. Never reads; NULL: say no. */
    int (*page_cached)(struct vfs_file *file, off_t off);
    /* readahead(2) and posix_fadvise WILLNEED (drop 0): bytes [off, end)
     * into memory now, as far as there is room; DONTNEED (drop 1): the whole
     * pages of the range out of it, but for dirty, mapped or busy ones. A hint:
     * no result. NULL: a file with nothing to fetch or drop. */
    void (*cache_advise)(struct vfs_file *file, uint64_t off, uint64_t end, int drop);
    /* A store is about to land in [off, off + len) through a shared mapping
     * that holds a copy of the file (mm/filecopy.c): give the range, inside the
     * file's size, the blocks its write-back will need, so a full disk is the
     * storing process's SIGBUS now, as Linux's page_mkwrite, not a write-back
     * that loses the data later. 0 or -ENOSPC/-EIO. */
    int (*mkwrite)(struct vfs_inode *in, uint64_t off, uint64_t len);
    /* Swap on a file (kernel/mm/swapon.c): the 512-byte sector holding byte pos
     * of the file, on the disk set in *bdev; 0 for a hole. */
    uint64_t (*bmap)(struct vfs_file *file, uint64_t pos, void **bdev);
    /* FS_IOC_FIEMAP: the runs of the file touching bytes [start, start+len),
     * merged where contiguous. Fills out[0..max) and returns how many there are
     * in all; the last of the file carries FIEMAP_EXTENT_LAST. NULL: EOPNOTSUPP. */
    int (*extents)(struct vfs_file *file, uint64_t start, uint64_t len, vfs_extent_t *out, uint32_t max);
    /* A file with no path (eventfd, epoll...): what /proc/<pid>/fd/<n> names it,
     * after "anon_inode:", as Linux does ("[eventfd]", "inotify"). */
    const char *anon_name;
    int               no_shared_write;   /* a shared mapping only reads (else ENODEV): its pages cannot go back at any time */
} vfs_fops_t;

/* ── inode ───────────────────────────────────────────────── */
/* The turn of the calls that move a file's end: what appends or writes past it, truncates
 * or allocates, one call at a time with all its pieces (Linux: i_rwsem), so the end an
 * append goes to is the end until it is done. It is in the filesystem's own record of the
 * file, which all its vfs_inodes share. Taken after a descriptor's position and before
 * any lock of the filesystem or of a mapping; a page fault never takes it. */
typedef struct {
    uint8_t         held;
    struct process *by;
} vfs_turn_t;

typedef struct vfs_inode {
    uint64_t     ino;
    mode_t       mode;
    uid_t        uid;
    gid_t        gid;
    uint64_t     size;
    uint32_t     nlink;
    uint32_t     i_flags;   /* S_* below: the generic inode flags (Linux inode->i_flags), set by the filesystem */
    uint32_t     fsflags;   /* FS_*_FL as a filesystem with no disk keeps them (tmpfs: shmem fsflags) */
    dev_t        rdev;
    uint32_t     sdev;      /* its st_dev (SDEV_MKDEV form) where one filesystem has several, as
                             * the subvolumes of btrfs; 0: its mount's */
    vfs_iops_t  *iops;
    vfs_fops_t  *fops;
    vfs_turn_t  *turn;      /* NULL: a file whose writes move no end (a device, /proc) */
    void        *priv;      /* filesystem-private data */
    void        *i_sb;      /* per-mount superblock (tmpfs/overlay); NULL otherwise */
    uint32_t     refcount;
    uint32_t     open_refs;       /* live open file descriptions referencing this inode */
    uint32_t     shown;     /* dentries that keep it (vfs_dentry_t.keeps); under grave_lock */
    struct process *vol_task;     /* whose syscall-end list holds it (grave_lock), or NULL:
                                   * a free by any task takes it off that list */
    uint32_t     deferred_unlink; /* no name left; evict once out of every file and walk */
    uint8_t      linkable;  /* an O_TMPFILE file opened without O_EXCL: linkat may give it a name (Linux I_LINKABLE) */
    uint32_t     no_cache;  /* 1: VFS must not cache children of this dir */
    uint8_t      static_inode; /* not from the heap (a filesystem's fixed directory, shared by
                                * its mounts): never freed, cached stays set */
    uint8_t      may_go;    /* its name may leave without an unlink (a device's node): a
                             * cached one is asked iops->revalidate first */
    uint8_t      dcache_ok; /* a no_cache dir's child that is the same for every reader
                             * (procfs's fixed names): cached all the same, so it has
                             * one dentry and a mount can sit on it */
    uint32_t     cached;    /* 1: owned by dentry tree or pipe; 0: free when last fd closes */
    uint32_t     priv_static; /* 1: priv borrows static/caller-owned data — do not kfree it */
    uint8_t      nsfs;        /* a namespace file (/proc/<pid>/ns/<kind>): nsfs on Linux, fstatfs says NSFS_MAGIC */
    uint32_t     seals;     /* memfd: F_SEAL_* (fcntl F_ADD_SEALS); 0 elsewhere */
    uint8_t      memfd;     /* made by memfd_create: sealable */
    uint8_t      secretmem; /* made by memfd_secret: mapped shared and locked only, never
                             * dumped, never read by another process (vm_access_remote) */
    uint32_t     vma_maps;  /* VMAs mapping this inode, in every space (vma_file_attach /
                             * vma_put_file): truncate skips the walk of every
                             * address space when none does (Linux mapping_mapped) */
    uint32_t     map_gen;   /* times mapped pages of it stopped being the file's
                             * (vm_file_pages_changed): a fault that got its page before
                             * one and comes to map it after asks the file again */
    uint8_t      sysv_shm;  /* a SysV shared memory segment's file: shmdt detaches its mappings;
                             * 3 once IPC_RMID marked it SHM_DEST while attached (it goes
                             * with its last mapping: shm_mapping_gone), 2 once removed
                             * (a new mapping of it is EIDRM) */
    uint8_t      rmdir_own; /* a directory rmdir does not test for emptiness: its filesystem's unlink
                             * decides (cgroupfs, whose control files are always there, as kernfs) */
    uint32_t     swapfile;  /* an active swap area (Linux S_SWAPFILE): swap writes its blocks
                             * itself, so writes, truncate and fallocate get ETXTBSY */
    uint32_t     exec_files; /* running images read from it as they are touched (kernel/elf.c,
                              * vfs_deny_write): no new writer, ETXTBSY, as Linux's */
    void        *xattrs;    /* extended attributes: vfs_xattr_t list (NULL if none) */
    struct vfs_acl *acl;    /* the access ACL in force, NULL: none (kernel/vfs_acl.h) */
    uint8_t      posixacl;  /* the filesystem keeps ACLs and takes the umask off itself (Linux IS_POSIXACL) */
    int64_t      atime, mtime, ctime;
    uint32_t     atime_nsec, mtime_nsec, ctime_nsec;
    void        *flock_ex;   /* vfs_file holding an exclusive flock, or NULL */
    int          flock_sh;   /* count of shared flock holders */
    struct vfs_file *leases; /* open files holding an F_SETLEASE lease on it (lease_lock) */
    uint32_t     write_refs; /* open files opened for writing: a read lease, an exec (vfs_deny_write) */
    uint8_t      plocked;    /* a record lock (fcntl) was put on it at some time: a close looks for the caller's */
    uint8_t      born_open;  /* memfd, shmem: its first open file writes and is not in write_refs */
    int          in_grave;   /* queued for iops->evict */
    void        *retired_by; /* who queued it: a debugging aid */
    int          dotdot_lookup; /* no_cache dir: lookup("..") names its parent, NULL at the mount root */
    int          lookup_copy;   /* made by lookup for one dentry: the cache may drop both, nothing is lost */
    struct vfs_inode *grave_next;
} vfs_inode_t;

/* ── open file instance ──────────────────────────────────── */
typedef struct vfs_file {
    vfs_inode_t *inode;
    off_t        pos;
    int          flags;
    uint32_t     refcount;
    char         path[256];
    void        *priv;       /* per-open private data (e.g. captured namespace) */
    int          flock_held; /* this open file's flock: 0, LOCK_SH(1) or LOCK_EX(2) */
    uint8_t      lease;      /* F_SETLEASE: its type + 1, 0 none */
    uint8_t      lease_to;   /* being broken: the type + 1 it must come down to, 0 not */
    uint8_t      write_counted; /* counted in its inode's write_refs */
    uint8_t      ll_notrunc;    /* Landlock: opened without TRUNCATE, so ftruncate is refused */
    uint8_t      path_held;     /* O_PATH, counted by its filesystem's path_hold */
    uint8_t      mnt_writer;    /* counted in its mount's writers */
    uint8_t      looked;        /* was in a table several threads share: one may look at it still (file_hold_seen) */
    uint8_t      plocked;       /* it has owned a record lock (F_OFD_SETLK): its last put looks for them */
    uint8_t      pos_held;      /* fdget_pos: 1 one call has the position, 2 and others may wait for it */
    uint64_t     lease_deadline; /* mono ns: the break is forced then (lease-break-time) */
    struct vfs_file *lease_next; /* the inode's next leased file */
    unsigned long mnt_flags; /* MS_* of the mount it was opened through; 0 if no path */
    char        *lpath;      /* kmalloc'd absolute path when it does not fit path[]; else NULL */
    void        *bdev;       /* block device of the filesystem it is on, held while open */
    uint32_t     sdev;       /* st_dev of that filesystem, for fstat */
    struct vfs_dirpos *at;   /* an open directory: where it stands; see vfs_file_dirpath */
    const void  *opened_root; /* the root its path starts from; compared, never followed (walk_fdlink) */
    int          owner;      /* F_SETOWN: a global pid (a tid for F_OWNER_TID), -pgrp, 0 none */
    int          owner_type; /* F_OWNER_TID 0, F_OWNER_PID 1, F_OWNER_PGRP 2 */
    int          owner_sig;  /* F_SETSIG: what O_ASYNC sends; 0 is SIGIO */
    uid_t        owner_uid, owner_euid; /* who set owner: it hears only what they may send */
    const void  *owner_asess;           /* and their asess, compared only */
    int          deny_write; /* counted in its inode's exec_files (vfs_deny_write) */
    struct vfs_mount *mnt;   /* the mount entry it was opened through, counted in its files */
    uint32_t     hup_gen;    /* a serial terminal: its hangup count when this was opened, 0 not counted.
                              * A FIFO opened to read, without a wait and with no writer: how many
                              * had opened it by then, plus one */
    struct ep_item *watches; /* what epolls watch of it: its last fput takes them out (epoll_file_release) */
} vfs_file_t;

/* ── directory entry (path tree node) ───────────────────── */
typedef struct vfs_dentry {
    char              name[256];
    vfs_inode_t      *inode;
    struct vfs_dentry *parent;
    struct vfs_dentry *child;    /* first child */
    struct vfs_dentry *next;     /* next sibling */
    uint32_t           pins;     /* mounts holding this dentry; unlink and umount refuse */
    uint32_t           retired;  /* waiting in the grave: a walk may still read it */
    uint8_t            shared;   /* its filesystem has other trees that show the same inodes, each with
                                  * dentries of its own (devtmpfs mounted twice, an overlay's upper layer) */
    uint8_t            keeps;    /* and so its inode stays as long as it does: counted in shown */
    uint8_t            going;    /* a mount is taken off it: set only while they are (mnt_prop_take) */
    int16_t            named_len;    /* the start of named_in's mnt_path that is this one's; -1: no name */
    struct vfs_mount  *named_in;     /* set only while the mounts are named (mounts_name), under vfs_lock */
    struct vfs_dentry *grave_next;   /* its own link: next stays what a walker follows */
    struct vfs_dentry **pprev;   /* the link pointing here (parent->child or a sibling's next); NULL if in no list */
    struct vfs_dentry *lru_prev, *lru_next;   /* cache order, newest first; under vfs_lock */
    uint32_t           holds;    /* open directories standing here: not evicted, and freed
                                  * after the last one closes; under grave_lock */
    uint32_t           asked;    /* lookups and changes of names in it under way: not evicted;
                                  * under vfs_lock */
    uint32_t           ups;      /* dentries whose parent this is, in its child list or not (a
                                  * removed directory still names it): it is not freed
                                  * under them, so a way up never ends in freed memory; under
                                  * grave_lock */
    uint32_t           graved;   /* on a grave list; under grave_lock */
    struct vfs_dentry *hnext, **hpprev;   /* the (parent, name) hash chain, while in a
                                           * child list; under vfs_lock */
    uint32_t           hval;
} vfs_dentry_t;

/* ── mount ───────────────────────────────────────────────── */
#define MNT_RO_FS 2   /* vfs_mount_t.ro_lock */

/* What a filesystem with a state of its own per superblock can be asked, beyond
 * kill_sb. Any of them may be NULL. */
typedef struct vfs_sb_ops {
    /* its options as /proc/mounts shows them, each with a comma before it, in
     * buf (sz bytes): the length. Under vfs_lock. */
    size_t (*show)(void *priv, char *buf, size_t sz);
    /* remounted read-only: everything on the disk, which then reads as cleanly
     * unmounted until something is written again. May sleep. */
    void   (*rest)(void *priv);
} vfs_sb_ops_t;

/* Something a path walk may still be reading. fn(d) runs once every syscall that
 * had walked a path when vfs_defer was called has finished, the caller's own
 * included. d is the caller's. */
typedef struct vfs_deferred {
    struct vfs_deferred *next;
    void               (*fn)(struct vfs_deferred *d);
} vfs_deferred_t;

/* a mount among those that carry one propagation number (kernel/mnt_prop.c) */
typedef struct { struct vfs_mount *next, *prev, *more; } vfs_mount_links_t;

typedef struct vfs_mount {
    /* what a walk of the table looks at in every entry, in one cache line */
    vfs_dentry_t      *mountpoint;
    vfs_dentry_t      *root;
    struct vfs_mount  *next;
    struct vfs_mount  *prev;
    /* its place in the tree (kernel/mnt_tree.c): it lies on mountpoint of parent, and only
     * a walk that is in parent sees it there. NULL: the top of a table or of a detached tree */
    struct vfs_mount  *parent, *hash_next;
    struct vfs_mount  *kids, *kid_last, *kid_next, *kid_prev;   /* those on it, oldest first */
    struct mnt_namespace *ns;         /* whose table it is in; NULL: none (detached, or gone) */
    struct vfs_mount  *twin;          /* its copy, while a tree is copied */
    uint32_t           mnt_id;        /* mountinfo's mount ID, fixed for the entry's life */
    int                pin_root;      /* root belongs to another mount's tree (session views) */
    const char        *fstype;        /* points at fstype_name (self-owned copy) */
    char               fstype_name[32];
    void              *priv;
    void             (*kill_sb)(void *priv);   /* umount destructor (tmpfs/overlay); may be NULL */
    void             (*get_sb)(void *priv);    /* bump sb refcount when a namespace clones the mount */
    int              (*remount_sb)(void *priv, const char *opts);   /* new options for a made
                                                * filesystem (mount -o remount, fsconfig): 0 or
                                                * -errno, nothing changed then. Under vfs_lock;
                                                * may be NULL: it has none to change */
    int              (*busy)(void *priv);      /* umount asks: nonzero while still in use. Under
                                                * vfs_lock, so it must not sleep; may be NULL */
    const vfs_sb_ops_t *sb_ops;                /* may be NULL */
    vfs_inode_t       *orig_inode;
    unsigned long      flags;         /* per-mount MS_RDONLY/NOSUID/NODEV/NOEXEC */
    /* What a less trusted user namespace may not undo (kernel/mnt_user.h): of the flags, those
     * that came with it (MS_NOATIME here: the whole choice of atime); and it does not come off or move by
     * itself, for it hides what is under it */
    unsigned long      lock_flags;
    int                locked;
    unsigned long      sb_user;       /* the user namespace that made its filesystem: its inum; 0: the first */
    unsigned long      clone_user;    /* and the one that made this record of it, on nothing yet (open_tree, fsmount) */
    struct vfs_mount  *tie_to;        /* while a tree is taken: a locked one stays on its parent */
    vfs_dentry_t      *tie_on;
    vfs_dentry_t      *was_root;      /* what it showed until a name of that was being removed: pinned by it still, and where a
                                       * way up from below ends as before. Its inode may be gone */
    int                shows_nothing; /* it was removed */
    int                tied;          /* it does, out of every table, and goes when that one does */
    int                ro_lock;       /* read-only for good: no remount may lift it. MNT_RO_FS: its
                                       * filesystem is only ever read, and one that asks is told */
    const char        *fs_opts;       /* the filesystem's own options, comma separated, while its
                                       * mount function runs; NULL: none */
    char               mnt_path[256]; /* its path from a task's root, while the table is listed */
    int                shown;         /* and whether there is one */
    void              *bdev;          /* block device under it, counted in its users; else NULL */
    struct vfs_mount  *sb_next, **sb_pprev;   /* the mounts by filesystem (sb_mounts) */
    uint32_t           sdev;          /* st_dev of everything on it, SDEV_MKDEV form: its disk's number,
                                       * else major 0; a bind shares its source's */
    char               source[128];   /* what mount(2) was given (Linux mnt_devname): "/dev/sda3",
                                       * "tmpfs", "none"; a bind keeps its source's */
    uint32_t           files;         /* open files opened through this entry: umount is EBUSY */
    uint32_t           ctx_holds;     /* of files, filesystem contexts (fsopen, fspick): they keep
                                       * the entry readable but, as on Linux, do not keep it mounted */
    uint32_t           writers;       /* of those, open for writing: a read-only remount is EBUSY */
    int                gone;          /* out of its table; the last of files frees it */
    int                sb_keep;       /* the boot's root: its filesystem and it stay for good */
    int                leaving;       /* while mounts are taken (mnt_take_tree): */
#define MNT_LEAVES      1             /* it is one of them (or its type changes, mnt_prop_change_marked) */
#define MNT_LEAVES_WITH 2             /* a copy of one: it goes too if nothing stays on it */
    int                left;          /* taken out of its table (vfs_lock): a bind's root is not pinned
                                       * any more, though who holds the entry may still look at the rest */
    int                detached;      /* made by fsmount/open_tree, in no table yet: the files
                                       * that name it keep it, the last one takes the filesystem
                                       * with it unless move_mount attached it meanwhile */
    int                expire_mark;   /* MNT_EXPIRE seen once (Linux mnt_expiry_mark) */
    /* propagation (kernel/mnt_prop.c): the peer group it is in (0: not shared),
     * the one it receives mount events from (0: not a slave), and whether a
     * bind of it is refused; then its links by those two numbers, and, for one event,
     * the mounts that receive it. Under vfs_lock. */
    uint32_t           prop_group;
    uint32_t           prop_master;
    int                unbindable;
    vfs_mount_links_t  prop_links[2];
    struct vfs_mount  *prop_list, *prop_lead, *prop_from, *prop_copy, *prop_to;
    uint32_t           prop_event, prop_n;
    struct vfs_deferred defer;        /* a walk may look at it until its call ends */
} vfs_mount_t;

/* the directory m shows, or showed: where the way up in it ends */
static inline vfs_dentry_t *mnt_top(const vfs_mount_t *m) { return m->was_root ? m->was_root : m->root; }

/* Where a path leads: a directory (or file) of one mount. m NULL: on none */
typedef struct { vfs_mount_t *m; vfs_dentry_t *d; } vfs_place_t;

/* ── file descriptor table ───────────────────────────────── */
#define FD_MAX      CONFIG_FD_MAX   /* soft default for RLIMIT_NOFILE; table grows beyond this */
#define FD_INIT_CAP CONFIG_FD_INIT_CAP

/* What a table has room for now: one block, so that a reader without the lock has the
 * size and the array that belong together. A larger one takes its place whole. */
typedef struct {
    void        *later;     /* kfree_after_looks' own */
    int          cap;       /* a multiple of 64 */
    uint64_t    *open_bm;   /* both behind files[] */
    uint64_t    *cloexec;
    vfs_file_t  *files[];
} fd_slots_t;

typedef struct {
    fd_slots_t  *s;         /* replaced and changed under lock; the threads that share the table
                             * read it without (fget_raw) */
    int          refcount;  /* number of threads sharing this table */
    int          rlim_nofile; /* RLIMIT_NOFILE soft cap: fd_alloc refuses fd >= this (EMFILE) */
    spinlock_t   lock __attribute__((aligned(64)));   /* whoever changes s; away from what every call reads */
} fd_table_t;

/* ── VMA (virtual memory area) ───────────────────────────── */
#include <kernel/lib/avl.h>
#define VMA_READ   0x1
#define VMA_WRITE  0x2
#define VMA_EXEC   0x4
#define VMA_USER   0x8
#define VMA_ANON   0x10
#define VMA_SHARED 0x20  /* MAP_SHARED — pages not COW'd on fork */
#define VMA_HUGE   0x40  /* MAP_HUGETLB — backed by 2 MB blocks */
#define VMA_HUGE_1G 0x80 /* MAP_HUGETLB | MAP_HUGE_1GB — 1 GB blocks */
#define VMA_LOCKED 0x100 /* mlock/MAP_LOCKED — prefaulted, exempt from future reclaim */
#define VMA_NOWRITE 0x200 /* MAP_SHARED of a read-only fd: mprotect must not add write */
#define VMA_NOEXEC  0x400 /* file from a noexec mount: mprotect must not add exec (Linux !VM_MAYEXEC) */
#define VMA_DONTFORK   0x800  /* MADV_DONTFORK: a forked child does not get it (Linux VM_DONTCOPY) */
#define VMA_WIPEONFORK 0x1000 /* MADV_WIPEONFORK: a forked child gets it zero-filled */
#define VMA_DONTDUMP   0x2000 /* MADV_DONTDUMP: left out of a core dump (Linux VM_DONTDUMP) */
#define VMA_GROWSDOWN  0x8000 /* MAP_GROWSDOWN: a fault just below grows it down, a guard gap from the region under it */
#define VMA_SECRET     0x20000 /* memfd_secret's pages: no other process reads them (ptrace, /proc/<pid>/mem, process_vm_readv), as Linux refuses GUP */
#define VMA_MKWRITE    0x10000 /* a shared copy of a file (filecopy): pages read-only until a store asks the file for blocks (Linux page_mkwrite) */
#define VMA_NOMERGE    0x4000 /* a fork's copy of a private anonymous region: never merged with a new one (Linux: its anon_vma is shared with the parent's) */
#define VMA_VDSO       0x200000 /* the kernel's own pages (vDSO, vvar): one not there is mapped again, by the offset pgoff (kernel/vdso.c, vdso_page) */
/* a task's main stack: anonymous memory that grows down to RLIMIT_STACK */
#define VMA_STACK_FLAGS (VMA_USER | VMA_ANON | VMA_READ | VMA_WRITE | VMA_GROWSDOWN)
#define VMA_SEALED     0x40000 /* mseal: no munmap, mprotect, mremap, MAP_FIXED over it, or discarding madvise of read-only private memory (Linux VM_SEALED) */

/* An address space's VMAs are a list in address order (next, prev) and an AVL
 * tree by address (node) over the same objects, both changed only by
 * vma_link_locked / vma_unlink_locked (kernel/syscall.c): walks go by the list,
 * lookups by the tree, in O(log n). The list was unsorted and every lookup
 * walked it: a process with 20000 mappings took seconds where Linux takes
 * milliseconds. A VMA's vaddr may change in place only within the gap its
 * neighbours leave, so the order holds. */
typedef struct vma {
    uint64_t    vaddr;
    uint64_t    size;
    uint32_t    flags;
    struct vma *next;
    struct vma *prev;
    struct avl_node node;
    /* A file mapping filled lazily (mm/vm.c, fault_file): the file, held by one
     * reference of this VMA, and its byte offset at vaddr. NULL: anonymous, or
     * a mapping whose pages were all put in at mmap time. */
    struct vfs_file *file;
    uint64_t    pgoff;
} vma_t;

/* ── VFS interface ───────────────────────────────────────── */
void       vfs_init(void);
int        vfs_mount(const char *path, const char *fstype, void *data);
int        vfs_mount_flags(const char *path, const char *fstype, void *data, unsigned long flags);
int        vfs_mount_src(const char *path, const char *fstype, void *data, unsigned long flags,
                         const char *source);   /* source: what /proc/mounts shows, NULL: default */
int        vfs_mount_opts(const char *path, const char *fstype, void *data, unsigned long flags,
                          const char *source, const char *opts);
int        vfs_remount(const char *path, unsigned long flags, const char *opts);   /* opts: the filesystem's own, or NULL */
int        vfs_mount_root(const char *fstype, void *data, unsigned long flags, const char *source,
                          const char *opts);   /* root=: the disk becomes /, boot only */
void vfs_file_accessed(struct vfs_file *f);   /* a read moves its atime (relatime etc.) */
unsigned long vfs_path_mnt_flags(const char *path);   /* MS_* of the mount covering path */
unsigned long vfs_parent_mnt_flags(const char *path);   /* the mount holding path's last name */
const char *vfs_fstype_name(int idx);
int vfs_fstype_index(const char *name);   /* position in that list, or -1 */
int vfs_fstype_count(void);

/* mount namespace — each holds a private list of mounts; processes following
 * different namespaces see different mount trees. */
typedef struct mnt_namespace {
    int            refcount;
    unsigned long  inum;
    struct vfs_mount *mounts;
    volatile uint32_t event;   /* mount table changes in this namespace (mountinfo poll) */
    struct poll_src   changed; /* and who waits for one */
    struct mnt_namespace *ns_next;   /* every table, from init_mnt_ns (vfs_lock) */
    struct vfs_mount *oldest;  /* the other end of mounts */
    struct vfs_mount *top;     /* the one all others lie on: "/" for setns(), with what is on it */
    unsigned int nmounts, coming;   /* how many, and how many an unfinished event adds */
    struct user_namespace *owner;   /* the user namespace it was made for (held); NULL: the first */
} mnt_namespace_t;

extern mnt_namespace_t init_mnt_ns;
/* Who may change the caller's mount table, as Linux's may_mount: CAP_SYS_ADMIN over the user
 * namespace the table was made in. vfs_mount_trusted: that of the machine; anyone else meets
 * the locks, and mounts only the types vfs_fstype_user names. */
int vfs_may_mount(void);
int vfs_mount_trusted(void);
int vfs_fstype_user(const char *fstype);
int vfs_mount_sb_mine(const vfs_mount_t *m);     /* the filesystem was made in the caller's user namespace */
/* What happens in a less trusted table is heard only in that one (inotify, dnotify): its number; 0: a trusted one */
unsigned long vfs_watch_scope(void);
unsigned long vfs_exec_flags(const struct vfs_file *f);   /* its mount's, to run it: nosuid when that is in another table (Linux mnt_may_suid) */
int vfs_mount_paths_of(const char *fstype, char *out, int cap);
mnt_namespace_t *current_mnt_ns(void);
mnt_namespace_t *mnt_ns_get(mnt_namespace_t *ns);
void             mnt_ns_put(mnt_namespace_t *ns);
/* A copy of old's table for a task in user namespace owner. Shared mounts stay
 * peers of the originals; a copy for another user namespace than old's
 * receives from them instead (slave), as Linux's CL_SHARED_TO_SLAVE. */
struct user_namespace;
mnt_namespace_t *mnt_ns_clone(mnt_namespace_t *old, struct user_namespace *owner);
mnt_namespace_t *mnt_ns_rooted(vfs_place_t root, unsigned long flags);
int              mnt_ns_root_open(mnt_namespace_t *ns, struct vfs_file **f);   /* an O_PATH file on what is on top of ns, its directory held as a root (vfs_root_get) */
vfs_mount_t     *vfs_mount_at(mnt_namespace_t *ns, vfs_dentry_t *mp, const char *fstype, void *data, unsigned long flags);
struct vfs_file;
mnt_namespace_t *nsfile_to_mnt(struct vfs_file *f);
int              vfs_move_mount(const char *src, const char *target);   /* MS_MOVE */
/* The new mount API's detached mounts (kernel/sys/syscall_mountapi.c) */
vfs_mount_t     *vfs_mount_new_detached(const char *fstype, void *data, unsigned long flags,
                                         const char *source, const char *opts, int *err);   /* fsconfig CMD_CREATE: data as mount(2)'s fill; *err why not, -EBUSY: the disk is another's */
vfs_mount_t     *vfs_mount_clone_detached(const char *path, int rec, int *err);   /* open_tree CLONE */
vfs_mount_t     *vfs_mount_clone_detached_of(vfs_mount_t *m, int rec, int *err);   /* the same of a held mount */
int              vfs_mount_fd(vfs_mount_t *m, int cloexec);   /* an O_PATH fd on its root */
int              vfs_mount_attach(vfs_mount_t *m, const char *target);   /* move_mount of a detached one */
vfs_mount_t     *vfs_mount_rooted(const char *path);   /* the mount path is the root of, held; NULL none */
vfs_mount_t     *vfs_file_mount_hold(struct vfs_file *f);   /* the mount f is the root of, held; NULL none */
int              vfs_mount_hold(vfs_mount_t *m);   /* 0: it is gone */
void             vfs_mount_put(vfs_mount_t *m);        /* a detached one goes with its last holder */
void             vfs_mount_ctx_hold(vfs_mount_t *m);   /* a hold already taken becomes a context's */
void             vfs_mount_ctx_put(vfs_mount_t *m);    /* a context's hold, released */
int              vfs_move_mount_of(vfs_mount_t *m, const char *target);   /* vfs_move_mount of a held mount */
int              vfs_mount_set_flags(vfs_mount_t *m, unsigned long set, unsigned long clr);   /* -EBUSY */
int              vfs_mount_remount_opts(vfs_mount_t *m, const char *opts);   /* its filesystem's options (remount_sb) */
int              vfs_mount_set_flags_below(vfs_mount_t *m, unsigned long set, unsigned long clr);   /* and its submounts */
/* pivot_root's part in the mounts, with the directories new_root and put_old: its
 * conditions, and the mount paths shown from the root follow. 0: the caller's root
 * is to become new_root; else -errno, nothing changed */
int              vfs_pivot(vfs_file_t *new_root, vfs_file_t *put_old);
/* In ns, a bind of the place of (its tree with rec), on top of what is at on. flags: MS_* of
 * its own, or VFS_BIND_AS_SOURCE */
#define VFS_BIND_AS_SOURCE (~0UL)
int              vfs_bind(mnt_namespace_t *ns, vfs_place_t on, vfs_place_t of, unsigned long flags, int rec);
vfs_place_t      vfs_place_top(vfs_place_t at);        /* at, or what is on top of it */
vfs_place_t      vfs_place_kept(const char *path, int down);   /* d pinned for the caller; down: what is on top */
vfs_place_t      vfs_place_walked(vfs_dentry_t *d);    /* d, which the task's last walk came to */
/* mount(2) MS_SHARED, MS_SLAVE, MS_PRIVATE or MS_UNBINDABLE (type) on the
 * mount whose root path is, with rec the mounts below it too: -EINVAL when
 * path is no mount's root */
int        vfs_mount_set_propagation(const char *path, unsigned long type, int rec);
void       vfs_mount_set_propagation_of(vfs_mount_t *m, unsigned long type, int rec);   /* of a held mount */
int        vfs_mount_unbindable_at(const char *path);   /* 1: the mount holding path refuses binds */
int        vfs_umount(const char *path, int detach);   /* detach: MNT_DETACH, users keep what they hold */
int        vfs_umount_expire(const char *path);        /* MNT_EXPIRE: -EAGAIN on the first call, then as vfs_umount */
int        vfs_mounted_here(const char *path, void *bdev);   /* 1: bdev is already mounted at path */
/* the mount table changed (mount, umount): /proc/<pid>/mounts and mountinfo
 * pollers see EPOLLPRI */
void       vfs_mounts_changed(void);
void       vfs_mounts_changed_in(mnt_namespace_t *ns);
void       vfs_inode_free(vfs_inode_t *in);    /* a lookup result no dentry took; no-op if cached */
void       vfs_defer(vfs_deferred_t *d);
void       vfs_inode_orphan(vfs_inode_t *in);
void       vfs_inode_put(vfs_inode_t *in);     /* an open (open_refs) lets go; the last one frees */
/* The files of the filesystems under a stacked one (overlay), held as an open
 * file holds its own; a directory's names are asked of its filesystem */
vfs_inode_t *vfs_layer_hold(vfs_inode_t *in);
void       vfs_layer_put(vfs_inode_t *in);                         /* may run under vfs_lock */
vfs_inode_t *vfs_layer_lookup(vfs_inode_t *dir, const char *name); /* held; NULL: no such name */
int        vfs_dir_dead(const vfs_inode_t *dir);   /* its name is gone (rmdir): no new names, no listing */  /* last name gone: iops->evict follows, in time */
struct process;
void       vfs_walk_done(struct process *p);
void       vfs_task_exit(struct process *p);
/* Around paths the kernel uses of its own accord, where no system call runs (a
 * kernel thread, the boot): what a walk finds stays until vfs_kernel_walked, as it
 * does for a system call until it returns. */
void       vfs_kernel_walk(void);
void       vfs_kernel_walked(void);
int        vfs_ll_check_file(vfs_file_t *f, uint64_t want);   /* Landlock on an open file, by its path */
int        vfs_ll_check_dentry(vfs_dentry_t *d, uint64_t want);
int        vfs_mkreg(const char *path, mode_t mode);   /* mknod(S_IFREG): made, not opened */        /* both, as a task ends */   /* syscall/task exit: the walks' unopened volatile inodes go */
int        vfs_may_write(vfs_inode_t *in);   /* 0, or -13: DAC for the current task */
int        vfs_may_open(vfs_inode_t *in, int acc);   /* 0, or -13: may the current task open in with O_ACCMODE acc */
int        vfs_open_exec(const char *path, vfs_file_t *src, int nofollow, vfs_file_t **fp);   /* execve's image, path's or src's file: held in *fp, in no descriptor table */
void       vfs_remove_privs(vfs_inode_t *in);   /* a write by one without CAP_FSETID: S_ISUID/S_ISGID go, as Linux file_remove_privs */
int        vfs_may_enter(vfs_inode_t *dir);  /* 0, or -13: search permission on dir */
int        vfs_may_search(vfs_inode_t *dir); /* 1, or 0 and the syscall reports EACCES */
void       vfs_walk_refuse(int err);         /* a lookup/readlink refusing a name it has: the syscall says err, not ENOENT */
int        vfs_path_searchable(const char *path); /* 0 unless a directory on the way refuses */
/* ── where a path starts ──
 * A kernel path starts at the caller's root ("/a/b"), or at a directory the system
 * call holds: a descriptor's, or the working directory. Such a directory is itself,
 * whatever its name leads to by now, so the path begins with "//", a byte that says
 * which one, and its name, which is there to be read and is never walked; the names
 * from it on follow ("//\1/a/b/x": x in the directory /a/b was). Whoever needs
 * a name for people (events, /proc, a log) takes vfs_path_text. */
#define VFS_FROM_LEN 3
#define VFS_FROM_MAX 4
static inline int vfs_path_held(const char *path)
{
	return path[0] == '/' && path[1] == '/' && path[2] > 0 && path[2] <= VFS_FROM_MAX;
}
static inline const char *vfs_path_text(const char *path)
{
	if (vfs_path_held(path)) path += VFS_FROM_LEN;
	return *path ? path : "/";
}
/* path (PATH_MAX bytes): the names from the open directory dir on, "" for dir itself,
 * become a path. name: what dir is called, NULL to have it found. 0 or -errno */
int        vfs_path_from(char *path, vfs_file_t *dir, const char *name);
int        vfs_path_from_cwd(char *path);     /* the same from the working directory */
int        vfs_path_given(char *path);        /* a name as a program wrote it, from its root or its cwd, does */
const char *vfs_path_names(const char *path); /* the names from where path starts on: what vfs_path_from was given */
/* a path to a directory, links followed, becomes one from that directory */
int        vfs_path_settle(char *path);
int        vfs_open_dir(const char *path, vfs_file_t **fp);   /* O_PATH, held in *fp */
int        vfs_open_place(const char *path, int flags, vfs_file_t **fp);   /* what path names, held and not opened (O_PATH); its name is where the links led */
/* another O_PATH file on the same place, in ns's mount table where it has that mount; NULL: no memory */
vfs_file_t *vfs_dir_reopen(vfs_file_t *dir, const mnt_namespace_t *ns);
vfs_dentry_t *vfs_dir_dentry(const vfs_file_t *dir);   /* NULL: a generated directory has none */
static inline vfs_file_t *vfs_file_hold(vfs_file_t *f)
{
	if (f) __atomic_add_fetch(&f->refcount, 1, __ATOMIC_RELAXED);
	return f;
}
/* f's place as a path from root (NULL: the caller's): 0, *top NULL when it is below
 * root, else the top of the tree it is in. 1: f has no place. -2: removed. -36 */
int        vfs_file_dirpath(vfs_file_t *f, vfs_file_t *root, char *out, vfs_dentry_t **top);
const char *vfs_file_name(const vfs_file_t *f);   /* the path it was opened by, "/" if none is known */
void       vfs_dentry_pin(vfs_dentry_t *d);
int        vfs_root_get(vfs_dentry_t *d);   /* d becomes a task's root: held until vfs_root_put; 0 if gone */
void       vfs_root_dup(vfs_dentry_t *d);   /* one more holder of a root already held */
void       vfs_root_put(vfs_dentry_t *d);
vfs_dentry_t *vfs_empty_root(void);           /* an empty root nothing can be made in */
void       vfs_dentry_unpin(vfs_dentry_t *d);
void       vfs_dentry_unpin_locked(vfs_dentry_t *d);   /* the same, vfs_lock held */
void       vfs_dentry_free_tree(vfs_dentry_t *root, int free_inodes);
/* Per-mount state for a filesystem that keeps none of its own: drops the tree on
 * the last unmount, after release(root_inode) if there is one. */
int        vfs_simple_sb(vfs_mount_t *mnt, void (*release)(vfs_inode_t *root));
size_t     vfs_proc_mounts(char *buf, size_t sz);
const char *vfs_path_fstype(const char *path);
const char *vfs_file_fstype(vfs_file_t *f);   /* the mount it was opened through, NULL if none */
int        vfs_statfs_sdev(uint32_t sdev, vfs_statfs_t *out);   /* by sdev (SDEV_MKDEV); -EINVAL if no mount */
int        vfs_sdev_fstype(uint32_t sdev, char *out, size_t n);  /* the disk filesystem on block device sdev; -ENODEV */
int        vfs_statfs_path(const char *path, vfs_statfs_t *out);   /* per-fs statfs op; <0 if none */
int        vfs_statfs_inode(vfs_inode_t *in, vfs_statfs_t *out);
size_t     vfs_proc_mountinfo(char *buf, size_t sz);
/* statmount and listmount (kernel/sys/syscall_mountapi.c). A mount's unique
 * 64-bit ID is its mountinfo ID past MNT_UNIQUE_ID_OFFSET, as Linux numbers
 * them: mountinfo IDs are never handed out twice here. */
#define MNT_UNIQUE_ID_OFFSET (1ULL << 31)
typedef struct vfs_mount_stat {
    uint32_t      mnt_id, parent_id;   /* mountinfo IDs; the root is its own parent */
    uint32_t      sdev;
    unsigned long flags;               /* MS_RDONLY, MS_NOSUID ... */
    int           shown;               /* the caller's root reaches it: point is where */
    char          point[256];
    char          fstype[32];
    char          source[128];
    uint32_t      peer_group, master, propagate_from;   /* mountinfo's shared:, master:, propagate_from: (0: none) */
    int           unbindable;
} vfs_mount_stat_t;
/* The mount of the caller's namespace with mountinfo ID id: 0, or -ENOENT. */
int        vfs_mount_stat(uint32_t id, vfs_mount_stat_t *out);
/* The filesystem of m, which the caller holds, was made read-only (vfs_sb_ops_t.rest) */
void       vfs_mount_rest(vfs_mount_t *m);
/* The mountinfo IDs, in no order, of the mounts below the one with ID top
 * (top itself left out), or with top 0 of every mount the caller's root
 * reaches; at most cap of them in ids. The number found (it may be more than
 * cap), or -ENOENT for a top not in the caller's namespace. */
long       vfs_mount_list(uint32_t top, uint32_t *ids, size_t cap);
int        vfs_open(const char *path, int flags, mode_t mode);
int        vfs_open_fds(fd_table_t *fds, uid_t uid, gid_t gid, mode_t umask,
                        const char *path, int flags, mode_t mode);
int        vfs_close(int fd);
int        vfs_flock(vfs_file_t *f, int cmd, int wait);   /* cmd: 1=LOCK_SH 2=LOCK_EX */
void       vfs_flock_release(vfs_file_t *f);
int        vfs_fsize_check(vfs_inode_t *in, off_t pos, size_t *len);   /* RLIMIT_FSIZE */
int        vfs_seal_write(vfs_inode_t *in, uint64_t pos, size_t len);   /* memfd seals: 0 or -EPERM */
int        vfs_seal_resize(vfs_inode_t *in, uint64_t len);              /* memfd seals: 0 or -EPERM */
int        vfs_real_path(const char *path, char *out);   /* links resolved; PATH_MAX out */
/* The group a new inode in a directory (mode dmode, group dgid) gets, as Linux's
 * inode_init_owner + mode_strip_sgid; *mode may gain S_ISGID (a directory in a
 * setgid one) or lose it (a group-executable file whose group the creator is
 * not in, without CAP_FSETID). dmode 0: no directory (a filesystem's root). */
gid_t      vfs_new_inode_gid(mode_t dmode, gid_t dgid, mode_t *mode);
/* File leases (fcntl F_SETLEASE): types are F_RDLCK 0, F_WRLCK 1, F_UNLCK 2. */
/* /proc/sys/fs/protected_*, in this order; proc_sys_fs(5) has the rules */
enum { VFS_PROTECTED_SYMLINKS, VFS_PROTECTED_HARDLINKS, VFS_PROTECTED_FIFOS, VFS_PROTECTED_REGULAR, VFS_PROTECTED_N };
extern const struct vfs_protected { int *v, max; } vfs_protected[VFS_PROTECTED_N];
extern int vfs_lease_break_time;                 /* /proc/sys/fs/lease-break-time, seconds */
long       vfs_lease_set(vfs_file_t *f, int type);
int        vfs_lease_get(vfs_file_t *f);
int        vfs_lease_break(vfs_inode_t *in, int for_write, int nonblock);
int        vfs_lease_break_truncate(vfs_inode_t *in);   /* truncate(2) by name */
void       vfs_file_signal_owner(vfs_file_t *f); /* kernel/sys/syscall_sig.c */
void       vfs_file_set_owner(vfs_file_t *f, int owner, int type); /* records the caller's uids */
int        vfs_posix_setlk(void *inode, long pid, int type, int64_t start, int64_t end);
int        vfs_posix_wait(void *inode, long pid, int type, int64_t start, int64_t end);
void       vfs_posix_unlock(void *inode, long pid, int64_t start, int64_t end);
int        vfs_posix_getlk(void *inode, long pid, int *type, int64_t *start, int64_t *end, int *holder_pid);
int        vfs_posix_locks(void);
void       vfs_posix_drop_pid(int pid);
void       vfs_posix_drop_pid_inode(void *inode, int pid);
void       vfs_posix_drop_ofd(vfs_file_t *f);
ssize_t    vfs_read(int fd, void *buf, size_t len);
ssize_t    vfs_write(int fd, const void *buf, size_t len);
off_t      vfs_seek(int fd, off_t off, int whence);
ssize_t vfs_pread(int fd, void *buf, size_t len, off_t off);          /* the shared position untouched */
ssize_t vfs_pwrite(int fd, const void *buf, size_t len, off_t off);
/* the same calls, with all their checks, on a file the caller holds */
ssize_t    vfs_file_read(vfs_file_t *f, void *buf, size_t len);
ssize_t    vfs_file_write(vfs_file_t *f, const void *buf, size_t len, off_t *pos);   /* pos NULL: f->pos */
ssize_t    vfs_file_pread(vfs_file_t *f, void *buf, size_t len, off_t off);
ssize_t    vfs_file_pwrite(vfs_file_t *f, const void *buf, size_t len, off_t off);
off_t      vfs_file_seek(vfs_file_t *f, off_t off, int whence);
/* The same on the kernel's own memory (hal.h, "File operation buffers"): the
 * file operation of an open file, read/write of one a call holds, and of a
 * descriptor */
ssize_t    vfs_kread(vfs_file_t *f, void *kbuf, size_t len);
ssize_t    vfs_kwrite(vfs_file_t *f, const void *kbuf, size_t len);
ssize_t    vfs_file_kread(vfs_file_t *f, void *kbuf, size_t len);
ssize_t    vfs_file_kpread(vfs_file_t *f, void *kbuf, size_t len, off_t off);
ssize_t    vfs_file_kwrite(vfs_file_t *f, const void *kbuf, size_t len);
ssize_t    vfs_kread_fd(int fd, void *kbuf, size_t len);
ssize_t    vfs_kwrite_fd(int fd, const void *kbuf, size_t len);
int        vfs_mkdir(const char *path, mode_t mode);
int        vfs_mkfifo(const char *path, mode_t mode);
int        vfs_mknod(const char *path, mode_t mode, dev_t dev);
void       fifo_init_inode(vfs_inode_t *in);
int        vfs_is_anon_pipe(const vfs_inode_t *in);   /* pipe(2)'s, not a FIFO on disk */
void      *pipe_of(vfs_file_t *file);                 /* the pipe behind an end, or NULL */
ssize_t    pipe_peek(vfs_file_t *file, void *kbuf, size_t len, int nonblock);   /* tee(2) */
ssize_t    pipe_hold(vfs_file_t *end, int write, size_t len, int nonblock, int whole, uint8_t **run);   /* splice(2) */
void       pipe_release(vfs_file_t *end, int write, uint8_t *run, size_t n);
int        vfs_unlink(const char *path);
int        vfs_remove(const char *path, int want_dir);   /* unlink (0) / rmdir (1), the kind checked by the fs where it can */
int        vfs_kernel_install(const char *path, const void *data, size_t len);   /* a new file with this in it */
/* A file the kernel itself writes, piece by piece and without a descriptor: open
 * makes it, or empties the regular file that has the name. 0 or a negative errno;
 * after a failed write the file has a part of the data. */
typedef struct vfs_kfile { vfs_file_t f; vfs_inode_t *held; } vfs_kfile_t;
int        vfs_kfile_open(vfs_kfile_t *k, const char *path);
int        vfs_kfile_write(vfs_kfile_t *k, const void *data, size_t len);
void       vfs_kfile_close(vfs_kfile_t *k);
int        vfs_symlink(const char *target, const char *linkpath);

int        vfs_stat(const char *path, vfs_stat_t *out);
#define RESOLVE_NO_XDEV       0x01   /* openat2(2) */
#define RESOLVE_NO_MAGICLINKS 0x02
#define RESOLVE_NO_SYMLINKS   0x04
#define RESOLVE_BENEATH       0x08
#define RESOLVE_IN_ROOT       0x10
#define RESOLVE_CACHED        0x20
int        vfs_open_resolve(char *path, int dirfd, int flags, mode_t mode, unsigned resolve);   /* path as given; it is overwritten */
int        vfs_link_file(vfs_file_t *f, const char *newpath);   /* AT_EMPTY_PATH of an O_TMPFILE file */
void       vfs_inode_unorphan(vfs_inode_t *in);                  /* an O_TMPFILE file named */
/* How much of a file goes to the disk */
#define VFS_SYNC_ALL   1   /* all of it, on stable storage: fsync(2), O_SYNC */
#define VFS_SYNC_DATA  2   /* what reading it back needs, so not its times: fdatasync(2), O_DSYNC */
#define VFS_SYNC_OUT   3   /* its contents, the disk may still have them in its cache: sync_file_range(2) */
#define VFS_SYNC_START 4   /* the same, and nobody waits for it */
int        vfs_sync_inode(vfs_inode_t *in, int how);
static inline int vfs_fsync_inode(vfs_inode_t *in) { return vfs_sync_inode(in, VFS_SYNC_ALL); }
ssize_t    vfs_write_synced(vfs_file_t *f, ssize_t r, int how);    /* after a write that gave r: O_DSYNC's and O_SYNC's part, and how (or 0) */
int        vfs_inode_getattr(vfs_inode_t *in, vfs_stat_t *out);   /* zeroed, then the filesystem's stat (or the inode's fields) */
uint64_t   vfs_stat_blocks(const vfs_stat_t *vs);                 /* st_blocks */
static inline uint32_t vfs_stat_blksize(const vfs_stat_t *vs) { return vs->blksize ? vs->blksize : 4096; }
uint32_t   vfs_stat_nlink(const vfs_stat_t *vs);                  /* st_nlink */
int        vfs_lstat(const char *path, vfs_stat_t *out);
extern void (*vfs_sb_gone_hook)(uint32_t sdev);   /* the last mount of a filesystem went (no lock held) */
uint32_t vfs_path_sdev(const char *path);   /* sdev of the filesystem path is on */
uint32_t vfs_path_mnt_id(const char *path); /* mountinfo ID of the mount holding it; 0 none */
int        vfs_readdir(const char *path, uint32_t idx, vfs_dirent_t *out);
int        vfs_rename(const char *old_path, const char *new_path);
#define VFS_RENAME_NOREPLACE 1   /* renameat2's RENAME_NOREPLACE */
#define VFS_RENAME_EXCHANGE  2   /* renameat2's RENAME_EXCHANGE */
int vfs_rename_flags(const char *old_path, const char *new_path, unsigned flags);
int        vfs_chmod(const char *path, mode_t mode);
int        vfs_chown(const char *path, uid_t uid, gid_t gid);
int        vfs_lchown(const char *path, uid_t uid, gid_t gid);
int        vfs_lutimes(const char *path, vfs_iattr_t *a, int explicit_times);
/* the inode of the last component, a symlink not followed; free it when !cached */
vfs_inode_t *vfs_lresolve(const char *path, int *ro);
int        vfs_lchmod(const char *path, mode_t mode);
int        vfs_chown_inode(vfs_inode_t *in, uid_t uid, gid_t gid);
int        vfs_chmod_inode(vfs_inode_t *in, mode_t mode);
int        vfs_utimes_inode(vfs_inode_t *in, vfs_iattr_t *a, int explicit_times);
int        vfs_inode_setattr(vfs_inode_t *in, const vfs_iattr_t *a);
int        vfs_iattr_apply(vfs_inode_t *in, const vfs_iattr_t *a);  /* the in-core edit */
int        ext2_sync_all(void);                 /* the write-back cache reaches the disk */
int        ext2_sync_inode(vfs_inode_t *in, int how);   /* VFS_SYNC_*; 1 when in is not ext2's */
void       ext2_shutdown_all(void);             /* last flush; the disks read as unmounted */
uint64_t   ext2_shrink(uint64_t want);          /* drop clean blocks; never sleeps */
int        vfs_dcache_shrink(int want);         /* drop up to want unheld dentries; how many went */
uint64_t   ext2_try_shrink(uint64_t want);      /* the same, taking no lock that is not free */
uint64_t   ext2_shrink_cg(void *cg, uint64_t want, int try);   /* clean blocks charged in cg's subtree */
int        procfs_dir_task(const vfs_inode_t *in, struct process **t); /* 1: a /proc/<pid> directory, *t its task held or NULL */
void       ext2_cache_stats(uint64_t *pages, uint64_t *dirty);   /* block cache, for /proc/meminfo */
uint64_t   tmpfs_used_total(void);              /* bytes in every tmpfs: Shmem */
uint64_t   pagefile_data_total(void);
uint64_t   pagefile_shmem_total(void);   /* the memfd, shared anonymous and SysV part */
int        arch_kvm_exits_fill(char *buf, size_t sz);   /* /proc/kvm_exits: "reason count" lines */           /* file data in RAM (ramfs, tmpfs, memfd, shm): Cached */
int        vfs_link(const char *oldpath, const char *newpath, int follow);   /* follow: AT_SYMLINK_FOLLOW */

/* fd_table helpers */
fd_table_t *fd_table_create(void);
fd_table_t *fd_table_copy(fd_table_t *old);
int         fd_table_over_nr_open(fd_table_t *t);   /* an open fd at or past fs.nr_open: a copy would be EMFILE */
void        epoll_file_release(vfs_file_t *f);   /* the file's last fput: out of every epoll */
int         fd_table_own(fd_table_t *t);         /* the caller's, and nobody else has it: no lock, no reference needed for a look */
int         fd_table_unshare(fd_table_t **tp);   /* a shared table becomes the caller's own copy; 0 or -ENOMEM */
#define CLONE_FILES 0x00000400   /* share the fd table (Linux value) */
void       fd_table_keep_only(fd_table_t *t, const int *keep, int n);
fd_table_t *fd_table_get(fd_table_t *t);   /* increment refcount, return t */
void        fd_table_put(fd_table_t *t);    /* decrement refcount; destroy when 0 */
int         fd_alloc(fd_table_t *t, vfs_file_t *f);
int         fd_put_at(fd_table_t *t, vfs_file_t *f, int fd, int cloexec);   /* dup2: what fd was is closed */
int         fd_alloc_from(fd_table_t *t, vfs_file_t *f, int start, int cloexec);   /* the first free number from start on */
int         fd_alloc_own(vfs_file_t *f, vfs_inode_t *in, int cloexec);   /* the caller's new fd for f on an inode of its own */
/* The file of a descriptor. There is no way to it without a hold: a call may
 * sleep, and another thread may close the descriptor or give its number to
 * another file meanwhile.
 *	FDGET(f, fd);
 *	if (!f.file) return -EBADF;
 * holds the file of the caller's own fd while f is in scope, and lets go at every
 * way out of it. A call looks its descriptor up once and passes the file on. It
 * counts nothing when no thread shares the table: only the caller could close the
 * descriptor then (Linux's fdget). A file kept longer, or one of another table,
 * takes fget, released with fput.
 * FDGET and fget refuse an O_PATH descriptor (NULL, so the caller says EBADF),
 * as Linux's fdget does: reading, writing, mapping, listing, locking and
 * ioctl go through them. The _raw forms take O_PATH too, for what Linux allows
 * on one: fstat(at)/statx, fstatfs, fchdir, dup, fcntl's descriptor commands,
 * the directory of an *at call, execveat, /proc/<pid>/fd, SCM_RIGHTS, kcmp. */
typedef struct { vfs_file_t *file; int counted, pos; } fdref_t;
fdref_t     fdget(int fd);
fdref_t     fdget_raw(int fd);
#define FDGET(name, fd)     fdref_t name __attribute__((cleanup(fdput))) = fdget(fd)
#define FDGET_RAW(name, fd) fdref_t name __attribute__((cleanup(fdput))) = fdget_raw(fd)
vfs_file_t *fget(fd_table_t *t, int fd);
vfs_file_t *fget_locked(fd_table_t *t, int fd);   /* closes nothing: for a caller inside a lock of a close */
vfs_file_t *fget_raw(fd_table_t *t, int fd);
int         fd_is_open(fd_table_t *t, int fd);   /* whether fd names a file, an O_PATH one too: now, not a moment later */
vfs_file_t *vfs_file_reopen(vfs_file_t *of, int flags);   /* a new description of of's file; fput */
vfs_file_t *vfs_file_on(vfs_file_t *of, vfs_inode_t *in, int flags);

/* in's turn. *t is for vfs_turn_end: NULL when there is none, or the caller is in it
 * already (a piece of a longer call). -EINTR when the caller is to die. */
int         vfs_turn_take(vfs_inode_t *in, vfs_turn_t **t);
void        vfs_turn_wait(vfs_inode_t *in, vfs_turn_t **t);   /* also for a caller that is to die */
int         vfs_write_turn(vfs_file_t *f, off_t pos, size_t len, vfs_turn_t **t);   /* only if the write can move the end */
void        vfs_turn_end(vfs_turn_t **t);
#define VFS_TURN(name) vfs_turn_t *name __attribute__((cleanup(vfs_turn_end))) = NULL
int         vfs_set_length(vfs_inode_t *in, off_t len);   /* of a regular file the caller may write, in its turn */

/* preadv2 and pwritev2, and io_uring's rw_flags */
#define RWF_HIPRI    0x01
#define RWF_DSYNC    0x02
#define RWF_SYNC     0x04
#define RWF_NOWAIT   0x08
#define RWF_APPEND   0x10
#define RWF_NOAPPEND 0x20
#define RWF_ATOMIC   0x40
#define RWF_KNOWN    0x7f
int         vfs_rwf_refused(const vfs_file_t *f, int rwf);              /* 0 or -errno, before a write with them */
ssize_t     vfs_rwf_synced(vfs_file_t *f, ssize_t r, int rwf);           /* after one that gave r */
/* The file an RWF_APPEND or RWF_NOAPPEND write goes through: f, or f with the other
 * O_APPEND in *c, whose position is then the caller's to give back. */
vfs_file_t *vfs_rwf_file(vfs_file_t *f, int rwf, vfs_file_t *c);
void        fput(vfs_file_t *f);           /* drop a fget reference (frees the file at refcount 0) */
static inline void fdput(fdref_t *r) { if (r->counted) fput(r->file); }
/* The same for a call that reads or moves the file's position (read, write, lseek,
 * getdents): a file or directory that others may have open too, by fork, dup or a
 * shared table, is one such call's at a time. Two processes that read one open file
 * each get their own bytes (Linux's fdget_pos). */
fdref_t     fdget_pos(int fd);
void        fdput_pos(fdref_t *r);
#define FDGET_POS(name, fd) fdref_t name __attribute__((cleanup(fdput_pos))) = fdget_pos(fd)
int         fd_close(fd_table_t *t, int fd);   /* what close(fd) does; -1: not open */
int         fd_names(fd_table_t *t, int fd, const vfs_file_t *f);
vfs_file_t *fd_remove(fd_table_t *t, int fd); /* atomically detach fd; caller fputs the result */
vfs_file_t *fd_remove_same(fd_table_t *t, int fd, const vfs_file_t *f); /* the same, only while fd still holds f */

int         fd_is_cloexec(fd_table_t *t, int fd);
void        fd_set_cloexec(fd_table_t *t, int fd, int v);
int         fd_table_cap(fd_table_t *t);   /* no open fd is this or more, now */

/* inotify VFS hook — set by inotify subsystem at first init */
typedef void (*vfs_inotify_fn_t)(const char *path, uint32_t mask, const char *name);
extern vfs_inotify_fn_t vfs_inotify_hook;
extern unsigned long inotify_max_user_instances, inotify_max_user_watches, inotify_max_queued_events;   /* /proc/sys/fs/inotify */
/* /proc/sys/fs/mqueue: queues_max, msg_max, msgsize_max, msg_default, msgsize_default (sys/syscall_ipc.c) */
typedef struct { const char *name; int *v; int min; long max; } mq_sysctl_t;
extern const mq_sysctl_t mq_sysctl[5];
extern volatile int vfs_inotify_users;   /* live inotify instances: 0 skips every event */
extern uint32_t vfs_inotify_cookie;      /* the rename the next MOVED_FROM/MOVED_TO pair belongs to */

/* pipe IPC */
int vfs_pipe(int pipefd[2], int flags);   /* pipe2's flags */
long pipe_fcntl_size(vfs_file_t *file, int set, unsigned long arg);   /* F_GETPIPE_SZ/F_SETPIPE_SZ */
/* A program's image, read from f as its pages are touched: from here no one may
 * open the file for writing or truncate it (ETXTBSY) until f is let go. 1 when
 * that holds now, that is, when nobody has the file open for writing; 0 when
 * somebody has, and the image must be read in at once. */
int vfs_deny_write(vfs_file_t *f);
/* a write or truncation of in refused: swap's area, or a running image */
static inline int vfs_inode_write_busy(const vfs_inode_t *in)
{
	return in->swapfile || __atomic_load_n(&in->exec_files, __ATOMIC_SEQ_CST);
}
void pipe_fcntl_async(vfs_file_t *file);                            /* O_ASYNC changed on a pipe end */
int vfs_file_set_async(vfs_file_t *file, int on);                   /* O_ASYNC on or off; -ENOTTY: not on this file */
void vfs_file_sigio(vfs_file_t *file);
void vfs_dnotify_flush(vfs_file_t *f, void *owner_fds);   /* fd closed: end its F_NOTIFY watch */                              /* tell an O_ASYNC file's owner */
extern unsigned long pipe_max_size;                                 /* /proc/sys/fs/pipe-max-size */
extern unsigned long pipe_user_pages_soft, pipe_user_pages_hard;     /* /proc/sys/fs/pipe-user-pages-{soft,hard} */

/* internal: dentry ops */
/* The result of a path through no_cache directories is not in the dentry tree:
 * it lives in a slot of the calling task until that task's next resolve. Only its
 * inode means anything, and a dentry kept past that must not be one. */
vfs_dentry_t *vfs_dentry_resolve(const char *path);
vfs_dentry_t *vfs_dentry_resolve_kept(const char *path);   /* pinned: vfs_dentry_unpin; for binds */
/* names below top come and go by another way too (an overlay's upper layer): what
 * the cache shows there keeps its inodes, as in a filesystem mounted twice */
void          vfs_dentry_share(vfs_dentry_t *top);
/* statx's STATX_ATTR_MOUNT_ROOT: 1 when what path names (links followed) or what
 * f was opened on is the root of a mount, else 0; the mount's mountinfo ID in
 * *mnt_id (0: none). -1: path names nothing. */
int vfs_path_mount_root(const char *path, uint32_t *mnt_id);
int vfs_file_mount_root(struct vfs_file *f, uint32_t *mnt_id);
vfs_dentry_t *vfs_dentry_child(vfs_dentry_t *dir, const char *name);
int        vfs_dentry_readonly(vfs_dentry_t *d);
int           vfs_dentry_is_volatile(const vfs_dentry_t *d);
int           vfs_dentry_count(void);
uint64_t      vfs_dcache_bytes(void);   /* dentries + their inodes on the heap: SReclaimable */
vfs_dentry_t *vfs_dentry_create(vfs_dentry_t *parent, const char *name, vfs_inode_t *inode);

/* extended attributes — generic per-inode key/value store */
#define XATTR_CREATE  1   /* fail (EEXIST) if the attribute already exists */
#define XATTR_REPLACE 2   /* fail (ENODATA) if the attribute does not exist */
/* A read-only mount keeps files, directories and links from being written. A
 * device, FIFO or socket on it only names something that is elsewhere: it opens
 * for writing as on any mount (sandboxes give programs a read-only /dev). */
static inline int vfs_ro_applies(uint32_t mode) { return S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode); }

int     vfs_inode_setxattr(vfs_inode_t *in, const char *name, const void *val, size_t len, int flags);
ssize_t vfs_inode_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size);
ssize_t vfs_inode_listxattr(vfs_inode_t *in, char *list, size_t size);
int     vfs_inode_removexattr(vfs_inode_t *in, const char *name);
/* The calls, on any filesystem and with ACLs: getxattr; setxattr, and removexattr with
 * flags -1, which stamp ctime. Who may was asked before. */
ssize_t vfs_xattr_get(vfs_inode_t *in, const char *name, void *val, size_t size);
int     vfs_xattr_change(vfs_inode_t *in, const char *name, const void *val, size_t len, int flags);
void    vfs_iattr_ctime(vfs_iattr_t *a);   /* and ctime, now */
/* mode without S_ISGID when the caller is neither in in's group nor has CAP_FSETID */
mode_t  vfs_sgid_allowed(vfs_inode_t *in, mode_t mode);
void    vfs_inode_free_xattrs(vfs_inode_t *in);

/* A filesystem type. fill makes a mount of it: 0, or -errno, which mount(2)
 * gives its caller (-1, no reason, is EINVAL). data is the block device of an
 * FS_ON_DISK type, whose options are mnt->fs_opts, the option string of
 * another, or NULL without options. */
#define FS_ON_DISK 1   /* its source names a block device */
typedef struct vfs_fstype {
	const char        *name;
	unsigned           props;     /* FS_* */
	int              (*fill)(vfs_mount_t *mnt, void *data);
	struct vfs_fstype *next;      /* the registry's */
} vfs_fstype_t;
void vfs_register_fstype(vfs_fstype_t *ft);   /* ft is kept: a static */
void vfs_register_fs(const char *name, int (*fill)(vfs_mount_t *, void *));   /* a type with no properties */
int  vfs_fstype_props(const char *name);      /* FS_*, or -ENODEV: this kernel has no such type */
uint32_t vfs_sdev_new(void);   /* a device number of its own (major 0), as a filesystem on no disk has */
int  vfs_file_is_socket(vfs_file_t *f);          /* sys/syscall_net.c */
/* A socket that is no stream: what is to be one message is written in one piece,
 * and what a read has no room for is gone. splice and sendfile make messages of
 * at most SPLICE_MSG_MAX bytes, 15 pages, as Linux does. */
int  vfs_file_takes_messages(vfs_file_t *f);
#define SPLICE_MSG_MAX 61440
long net_sendmsg_file(vfs_file_t *f, const void *umsg, int flags);   /* sendmsg(2), for io_uring; sys/syscall_net.c */
long net_recvmsg_file(vfs_file_t *f, void *umsg, int flags);         /* recvmsg(2), for io_uring */

/* filesystems without a header of their own, registered by vfs_init() */
void fat_register(void);
void exfat_register(void);
void ntfs_register(void);
/* One rename at a time in a filesystem that has its own order of them */
typedef struct rename_turn {
    spinlock_t   lock;
    int          taken;
    wait_queue_t wait;
} rename_turn_t;
/* While a call that walked a path goes on, nothing removed anywhere is freed: until
 * this instant it may wait for a program, no matter how often it asks. 0: no walk. */
uint64_t vfs_walk_limit(void);
void fuse_register(void);
extern uint32_t vfs_rename_turns;   /* how many mounts have iops->rename_turn */
int  vfs_renaming(void);            /* the caller holds the lock of all renames: ask nobody outside the kernel */
void iso9660_register(void);
void sysfs_register(void);
void mqueue_fs_register(void);   /* kernel/sys/syscall_ipc.c */
void hugetlbfs_register(void);

/* sysfs subtrees that drivers provide */
/* drivers/gpu/drm/drm_sysfs.c: "dev/char", "class/drm", "pci/drm" (the drm
 * directory of the display's PCI function, drm_sysfs_pci_bdf(); -1 for none),
 * or "devices/platform" (there when drm_sysfs_platform(): a display on no PCI bus) */
vfs_inode_t *drm_sysfs_root(const char *where);
int drm_sysfs_pci_bdf(void);
int drm_sysfs_platform(void);
/* kernel/fs/sysfs.c: a symlink in sysfs directory from to to, both given from
 * /sys ("/class/drm", "/devices/..."), in Linux's relative form; and the
 * directory of PCI function bdf (bus << 8 | dev << 3 | fn) in /sys/devices,
 * its length or -1 */
vfs_inode_t *sysfs_link(const char *from, const char *to);
/* the text of that link into buf: 0 or -ENAMETOOLONG */
int sysfs_relpath(const char *from, const char *to, char *buf, size_t sz);
/* kernel/fs/sysfs.c: /sys/devices/virtual's entries past input/ (block, net) */
vfs_inode_t *sysfs_virtual_lookup(const char *name);
int sysfs_virtual_readdir(uint32_t idx, vfs_dirent_t *out);
int sysfs_pci_devpath(int bdf, char *o, int cap);
struct netdev;
void sysfs_net_moved(struct netdev *d, const char *old);   /* the "move" event of a renamed interface */
void sysfs_net_event(struct netdev *d, const char *action);   /* "add", "remove": it came or went after boot */
/* drivers/input/input_sysfs.c: "class/input" or "devices/virtual"; and the
 * 13:M entries of /sys/dev/char, listed after DRM's */
vfs_inode_t *input_sysfs_root(const char *which);
vfs_inode_t *input_sysfs_devchar_lookup(const char *name);
int input_sysfs_devchar_readdir(uint32_t idx, vfs_dirent_t *out);
vfs_inode_t *thermal_sysfs_file(void);            /* drivers/thermal/thermal_guard.c */
vfs_inode_t *casper_ec_sysfs_file(void);          /* drivers/platform/casper_ec_node.c */

#endif
