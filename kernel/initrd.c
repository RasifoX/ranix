/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/vfs.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/lib/cpio.h>
#include <kernel/lib/unpack.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/init.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/kout.h>
#include <kernel/watchdog.h>
#include <uapi/limits.h>

uint64_t boot_initrd_start = 0;
uint64_t boot_initrd_size  = 0;
int      boot_initrd_in_ram;

/* A file that would leave the kernel less than this to run on is left out:
 * an initramfs bigger than memory then boots without it, instead of starving
 * everything after it. In pages: 1/8 of a small memory, 16 MB from 128 MB on,
 * 1/32 of a large one. (16 MB at least left every file out of a 16 MB machine.) */
static uint64_t initrd_reserve_pages(void)
{
    uint64_t all = buddy_total_pages(), r = all / 32, min = (16ULL << 20) / PAGE_SIZE;
    if (min > all / 8) min = all / 8;
    return r > min ? r : min;
}

/* The image's own pages go to the allocator as the reading passes them, also
 * inside a file: memory holds each file once, not the archive and the files, so
 * an initramfs boots in half of what it took and leaves nothing behind. The
 * first and the last page may hold something else the boot loader put there;
 * they stay. upto: a direct-map address, everything before it has been read. */
#define INITRD_STEP (64 * 1024)
static uint64_t initrd_given;
static void initrd_give_back(uint64_t upto)
{
    if (!boot_initrd_in_ram) return;
    uint64_t pa = VIRT_TO_PHYS(upto) & PAGE_MASK;
    if (!initrd_given) initrd_given = (boot_initrd_start + PAGE_SIZE - 1) & PAGE_MASK;
    if (pa <= initrd_given) return;
    pmm_free_region(initrd_given, pa - initrd_given);
    initrd_given = pa;
}

static unsigned long skipped_files, skipped_bytes;
static unsigned long initrd_files;            /* installed, for initrd_panic_note */
static const char   *initrd_why;              /* what was wrong with the image, or NULL */

/* ── unpacking ───────────────────────────────────────────────────────────── */

/* a name with more names (c_nlink > 1), until its archive ends */
typedef struct link { struct link *next; uint32_t ino, major, minor; char path[]; } link_t;
/* a directory's time, set last: every file made in it changes it */
typedef struct dirtime { struct dirtime *next; uint32_t mtime; char path[]; } dirtime_t;

/* what is still to be done for the member being read */
enum { NOTHING, ATTRS, FILE_DATA, LINK_TARGET };

typedef struct {
    cpio_t         c;                         /* first: the reader hands it to the functions below */
    int            todo, packed, verbose;     /* packed: the archive comes out of a compressed one */
    unsigned long  files, bytes, failed;
    vfs_kfile_t    file;
    link_t        *links[64];
    dirtime_t     *dirs;
    char           path[CPIO_NAME_MAX + 1];   /* the member's, from / */
    char           target[PATH_MAX];
    uint32_t       target_len;
} unpacker_t;

static void complain(unpacker_t *u, const char *what, int r)
{
    if (u->failed++ < 10) kprintf(KERN_ERR "initrd: %s: %s (error %d)\n", u->path, what, r);
}

static link_t **link_slot(unpacker_t *u, const cpio_member_t *m) { return &u->links[(m->ino ^ m->minor) % 64]; }

static const char *link_find(unpacker_t *u, const cpio_member_t *m)
{
    if (m->nlink < 2) return NULL;
    for (link_t *l = *link_slot(u, m); l; l = l->next)
        if (l->ino == m->ino && l->major == m->major && l->minor == m->minor) return l->path;
    return NULL;
}

static void link_add(unpacker_t *u, const cpio_member_t *m)
{
    size_t n = strlen(u->path) + 1;
    link_t *l = m->nlink < 2 ? NULL : kmalloc_buf(sizeof *l + n), **slot = link_slot(u, m);
    if (!l) return;
    l->ino = m->ino;
    l->major = m->major;
    l->minor = m->minor;
    memcpy(l->path, u->path, n);
    l->next = *slot;
    *slot = l;
}

static void archive_done(cpio_t *c)
{
    unpacker_t *u = (unpacker_t *)c;
    for (int i = 0; i < 64; i++)
        for (link_t *l; (l = u->links[i]); kfree(l)) u->links[i] = l->next;
}

/* Owner, times and, but for a symbolic link, mode of what has the member's name.
 * What is mounted already (/dev, /proc) keeps its own. */
static void set_attrs(const char *path, const cpio_member_t *m)
{
    int ro;
    vfs_stat_t st;
    if (vfs_lstat(path, &st) || st.sdev != vfs_path_sdev("/")) return;
    vfs_inode_t *in = vfs_lresolve(path, &ro);
    if (!in) return;
    vfs_iattr_t a = { .valid = ATTR_UID | ATTR_GID | ATTR_ATIME | ATTR_MTIME, .uid = m->uid, .gid = m->gid,
                      .atime = m->mtime, .mtime = m->mtime };
    if (!S_ISLNK(in->mode)) {
        a.valid |= ATTR_MODE;
        a.mode = m->mode & 07777;
    }
    vfs_inode_setattr(in, &a);
    if (!in->cached) vfs_inode_free(in);
}

/* as mknod(2) takes it */
static dev_t node_dev(uint32_t major, uint32_t minor) { return (minor & 0xFF) | major << 8 | (minor & ~0xFFu) << 12; }

static int no_room(unpacker_t *u, const cpio_member_t *m)
{
    skipped_files++;
    skipped_bytes += m->size;
    u->todo = NOTHING;
    return 0;
}

static int file_begin(unpacker_t *u, const cpio_member_t *m)
{
    uint64_t pages = ((uint64_t)m->size + PAGE_SIZE - 1) / PAGE_SIZE;
    /* given back as it is read, an archive makes room for the file itself */
    if (!u->packed && boot_initrd_in_ram && pages > 2 * INITRD_STEP / PAGE_SIZE) pages = 2 * INITRD_STEP / PAGE_SIZE;
    if (pmm_free_pages() < pages + initrd_reserve_pages()) return no_room(u, m);
    int r = vfs_kfile_open(&u->file, u->path);
    if (!r) u->todo = FILE_DATA;
    return r;
}

static int member_begin(cpio_t *c, const cpio_member_t *m)
{
    unpacker_t *u = (unpacker_t *)c;
    const char *name = m->name;
    u->todo = NOTHING;
    /* names are relative to the root: "bin/sh", "./bin/sh", "." */
    for (;;) {
        if (*name == '/') name++;
        else if (name[0] == '.' && (name[1] == '/' || !name[1])) name++;
        else break;
    }
    size_t n = strlen(name);
    while (n && name[n - 1] == '/') n--;      /* "etc/", as mkinitcpio has its directories */
    if (!m->name[0] || n + 1 >= PATH_MAX) {
        complain(u, "the name after it is longer than a path can be", -ENAMETOOLONG);
        return 0;
    }
    u->path[0] = '/';
    memcpy(u->path + 1, name, n);
    u->path[n + 1] = 0;
    if (u->verbose) kprintf(KERN_DEBUG "initrd: %s (mode %o, size %u)\n", u->path, m->mode, m->size);
    if (n) u->files++;
    u->bytes += m->size;
    u->todo = ATTRS;

    vfs_stat_t st;
    uint32_t type = m->mode & 0170000;
    int there = !n || vfs_lstat(u->path, &st) == 0, r = 0;
    /* a name in the image replaces what has it: an archive before this one may have made it */
    if (n && there && (type == S_IFLNK || (st.mode & 0170000) != type) &&
        vfs_remove(u->path, S_ISDIR(st.mode)) == 0) there = 0;
    if (type == S_IFDIR) {
        if (!there) r = vfs_mkdir(u->path, 0755);
        size_t len = n + 2;
        dirtime_t *d = r ? NULL : kmalloc_buf(sizeof *d + len);
        if (d) {
            d->mtime = m->mtime;
            memcpy(d->path, u->path, len);
            d->next = u->dirs;
            u->dirs = d;
        }
    } else if (type == S_IFLNK) {
        u->todo = LINK_TARGET;
        u->target_len = 0;
    } else if (type == S_IFREG || type == S_IFCHR || type == S_IFBLK || type == S_IFIFO || type == S_IFSOCK) {
        const char *first = link_find(u, m);
        if (first && strcmp(first, u->path)) {
            if (there) there = vfs_remove(u->path, 0) != 0;
            if (vfs_link(first, u->path, 0)) first = NULL;   /* that name is gone: a file of its own */
        }
        if (!first && type != S_IFREG && !there)
            r = vfs_mknod(u->path, type | 0600, node_dev(m->rmajor, m->rminor));
        /* the data may come with any of the names, and is the file's then */
        if (!r && type == S_IFREG && (!first || m->size)) r = file_begin(u, m);
        if (!r && !first) link_add(u, m);
    } else {
        r = -EINVAL;
    }
    if (r) {
        complain(u, "cannot be made", r);
        u->todo = NOTHING;
    }
    return 0;
}

static int member_data(cpio_t *c, const uint8_t *p, size_t n)
{
    unpacker_t *u = (unpacker_t *)c;
    if (u->todo == LINK_TARGET) {
        if (u->target_len + n < sizeof u->target) memcpy(u->target + u->target_len, p, n);
        u->target_len += (uint32_t)n;
    } else if (u->todo == FILE_DATA) {
        int r = vfs_kfile_write(&u->file, p, n);
        if (!r) return 0;
        vfs_kfile_close(&u->file);
        vfs_unlink(u->path);                  /* a part of the file is no file, and its pages go back */
        if (r == -ENOSPC) return no_room(u, &c->m);
        complain(u, "cannot be written", r);
        u->todo = NOTHING;
    }
    return 0;
}

static int member_end(cpio_t *c)
{
    unpacker_t *u = (unpacker_t *)c;
    int r = 0;
    if (u->todo == NOTHING) return 0;
    if (u->todo == FILE_DATA) vfs_kfile_close(&u->file);
    if (u->todo == LINK_TARGET) {
        if (!u->target_len || u->target_len >= sizeof u->target) {
            r = u->target_len ? -ENAMETOOLONG : -ENOENT;
        } else {
            u->target[u->target_len] = 0;
            r = vfs_symlink(u->target, u->path);
        }
    }
    if (r) complain(u, "cannot be made", r);
    else set_attrs(u->path, &c->m);
    u->todo = NOTHING;
    return 0;
}

/* the image, read in steps */
typedef struct { unpack_in_t in; const uint8_t *start, *at, *end; } image_t;

static int image_more(unpack_in_t *in)
{
    image_t *im = (image_t *)in;
    initrd_give_back((uint64_t)(uintptr_t)im->at);
    if (im->at == im->end) return 0;
    watchdog_touch();
    size_t left = (size_t)(im->end - im->at);
    in->at = im->at;
    in->end = im->at += left < INITRD_STEP ? left : INITRD_STEP;
    return 1;
}

/* where the data of a compressed archive goes */
typedef struct { unpack_out_t out; cpio_t *c; } sink_t;

static int sink_write(unpack_out_t *out, const uint8_t *p, size_t n)
{
    cpio_t *c = ((sink_t *)out)->c;
    long r = cpio_feed(c, p, n);
    if (r < 0) return (int)r;
    if ((size_t)r == n) return 0;
    c->why = "what is packed in it is no cpio archive";
    return -EINVAL;
}

/* Everything in the image: cpio archives as they are or compressed, in any
 * order, with zeros between them. kind: what was being read, for a message. */
static int image_read(image_t *im, unpacker_t *u, const char **kind)
{
    sink_t sink = { { sink_write }, &u->c };
    while (im->in.at < im->in.end || image_more(&im->in)) {
        *kind = "cpio";
        u->packed = 0;
        long k = cpio_feed(&u->c, im->in.at, (size_t)(im->in.end - im->in.at));
        im->in.at += u->c.took;
        if (k < 0) return (int)k;
        if (im->in.at == im->in.end) continue;
        /* the reader is between two archives, and this is none */
        *kind = unpack_format(im->in.at, (size_t)(im->end - im->in.at));
        if (!*kind) *kind = "unknown data";
        u->packed = 1;
        int r = unpack(&im->in, &sink.out, &u->c.why);
        if (!r) r = cpio_finish(&u->c);
        if (r) return r;
    }
    return cpio_finish(&u->c);
}

static void unpack_image(void)
{
    unpacker_t *u = kmalloc_buf(sizeof *u);
    if (!u) {
        kprintf(KERN_ERR "initrd: no memory to unpack it\n");
        initrd_why = "no memory to unpack it";
        return;
    }
    memset(u, 0, sizeof *u);
    u->c.begin = member_begin;
    u->c.data = member_data;
    u->c.end = member_end;
    u->c.trailer = archive_done;
    u->verbose = cmdline_has("initrd.debug");

    const uint8_t *start = (const uint8_t *)PHYS_TO_VIRT(boot_initrd_start);
    image_t im = { { NULL, NULL, image_more }, start, start, start + boot_initrd_size };
    const char *kind = "";
    int r = image_read(&im, u, &kind);
    if (r) {
        initrd_why = u->c.why ? u->c.why : r == -ENOMEM ? "no memory to unpack it" : "it cannot be read";
        kprintf(KERN_ERR "initrd: %s, byte %llu of %llu: %s; the last name read: %s\n", kind,
                (unsigned long long)(im.in.at - im.start), (unsigned long long)boot_initrd_size, initrd_why,
                u->path[0] ? u->path : "none");
    }
    if (u->todo == FILE_DATA) {
        vfs_kfile_close(&u->file);
        vfs_unlink(u->path);
    }
    initrd_give_back((uint64_t)(uintptr_t)im.end);
    archive_done(&u->c);
    for (dirtime_t *d; (d = u->dirs); kfree(d)) {
        u->dirs = d->next;
        int ro;
        vfs_inode_t *in = vfs_lresolve(d->path, &ro);
        vfs_iattr_t a = { .valid = ATTR_ATIME | ATTR_MTIME, .atime = d->mtime, .mtime = d->mtime };
        if (in && S_ISDIR(in->mode)) vfs_inode_setattr(in, &a);
        if (in && !in->cached) vfs_inode_free(in);
    }

    initrd_files = u->files - skipped_files;
    kprintf(KERN_INFO "initrd: %lu files, %lu bytes\n", initrd_files, u->bytes - skipped_bytes);
    if (u->failed) kprintf(KERN_ERR "initrd: %lu names could not be made\n", u->failed);
    if (skipped_files)
        kprintf(KERN_ERR "initrd: out of memory: %lu files (%lu MB) left out, %llu MB kept for the kernel\n",
                skipped_files, skipped_bytes >> 20, (initrd_reserve_pages() * PAGE_SIZE) >> 20);
    kfree(u);
}

void initrd_init(void)
{
    if (boot_initrd_start == 0 || boot_initrd_size == 0) {
        kprintf(KERN_WARN "initrd: no boot initramfs found\n");
        return;
    }
    kprintf(KERN_DEBUG "initrd: at 0x%llx (size %llu)\n", (unsigned long long)PHYS_TO_VIRT(boot_initrd_start),
            (unsigned long long)boot_initrd_size);
    unpack_image();

    /* /etc skeleton — only install if not already provided by initramfs */
    vfs_mkdir("/etc", 0755);
    static const char hosts[]   = "127.0.0.1\tlocalhost\n";
    static const char resolv[]  = "nameserver 8.8.8.8\n";
    static const char environ[] = "LANG=C\nPATH=/bin:/usr/bin\nTERM=vt100\n";
    if (!vfs_dentry_resolve("/etc/passwd"))
        vfs_kernel_install("/etc/passwd",      (const uint8_t *)"root:x:0:0:root:/root:/bin/bash\n", 32);
    if (!vfs_dentry_resolve("/etc/group"))
        vfs_kernel_install("/etc/group",       (const uint8_t *)"root:x:0:\n", 10);
    if (!vfs_dentry_resolve("/etc/hosts"))
        vfs_kernel_install("/etc/hosts",       (const uint8_t *)hosts,   sizeof(hosts)   - 1);
    if (!vfs_dentry_resolve("/etc/resolv.conf"))
        vfs_kernel_install("/etc/resolv.conf", (const uint8_t *)resolv,  sizeof(resolv)  - 1);
    if (!vfs_dentry_resolve("/etc/environment"))
        vfs_kernel_install("/etc/environment", (const uint8_t *)environ, sizeof(environ) - 1);
    /* standard directories */
    vfs_mkdir("/root", 0700);
    vfs_mkdir("/tmp",  01777);
    int ro;
    vfs_inode_t *tmp = vfs_lresolve("/tmp", &ro);   /* root 1777 whatever the cpio entry or umask said */
    if (tmp) vfs_inode_setattr(tmp, &(vfs_iattr_t){ .valid = ATTR_MODE | ATTR_UID | ATTR_GID, .mode = 01777 });
    vfs_mkdir("/run",  0755);
    vfs_mkdir("/sys",  0555);
    vfs_mkdir("/var",  0755);
    vfs_mkdir("/usr",  0755);
    vfs_mkdir("/proc", 0555);
}

/* What the initramfs gave, as a line for the panic screen when no init runs:
 * whether the boot loader passed one, how much of it was taken, and why not. */
void initrd_panic_note(void)
{
    char line[160];
    kout_t o;
    kout_init(&o, line, sizeof line);
    kout_s(&o, "initramfs ");
    if (!boot_initrd_start || !boot_initrd_size) {
        kout_s(&o, "none: the boot loader passed no module (GRUB module2 line?)");
    } else {
        kout_u(&o, boot_initrd_size >> 10);
        kout_s(&o, " KB, ");
        kout_u(&o, initrd_files);
        kout_s(&o, " files");
        if (initrd_why) {
            kout_s(&o, ", then ");
            kout_s(&o, initrd_why);
        }
        if (skipped_files) {
            kout_s(&o, ", ");
            kout_u(&o, skipped_files);
            kout_s(&o, " left out: ");
            kout_u(&o, skipped_bytes >> 20);
            kout_s(&o, " MB did not fit in ");
            kout_u(&o, (buddy_total_pages() * PAGE_SIZE) >> 20);
            kout_s(&o, " MB of memory");
        }
    }
    kpanic_note(line);
}
