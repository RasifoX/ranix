/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/vfs.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/mmu.h>
#include <kernel/cmdline.h>
#include <kernel/init.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/kout.h>

uint64_t boot_initrd_start = 0;
uint64_t boot_initrd_size  = 0;
int      boot_initrd_in_ram;

struct cpio_newc_header {
    char c_magic[6];
    char c_ino[8];
    char c_mode[8];
    char c_uid[8];
    char c_gid[8];
    char c_nlink[8];
    char c_mtime[8];
    char c_filesize[8];
    char c_devmajor[8];
    char c_devminor[8];
    char c_rdevmajor[8];
    char c_rdevminor[8];
    char c_namesize[8];
    char c_check[8];
};

static uint32_t parse_hex8(const char *str) {
    uint32_t val = 0;
    for (int i = 0; i < 8; i++) {
        val <<= 4;
        if (str[i] >= '0' && str[i] <= '9') val |= (str[i] - '0');
        else if (str[i] >= 'A' && str[i] <= 'F') val |= (str[i] - 'A' + 10);
        else if (str[i] >= 'a' && str[i] <= 'f') val |= (str[i] - 'a' + 10);
    }
    return val;
}

static void inode_apply_meta(const char *path, uint32_t uid, uint32_t gid, uint32_t mode)
{
    vfs_dentry_t *d = vfs_dentry_resolve(path);
    if (!d || !d->inode) return;
    d->inode->uid  = uid;
    d->inode->gid  = gid;
    d->inode->mode = (d->inode->mode & 0170000) | (mode & 07777);
}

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

/* The archive's own pages go to the allocator as the reading passes them, also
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

static void initrd_passed(const void *upto) { initrd_give_back((uint64_t)(uintptr_t)upto); }

static unsigned long skipped_files, skipped_bytes;
static unsigned long initrd_files;            /* installed, for initrd_panic_note */
static int initrd_bad_magic;

static void install(const char *path, const uint8_t *data, unsigned int len,
                    uint32_t mode, uint32_t uid, uint32_t gid)
{
    /* CPIO contains full paths like "bin/sh": "/" goes before it if missing. A
     * copy always: the page the name is in may be gone once the data is read. */
    char fullpath[256];
    int n = 0;
    if (path[0] != '/') fullpath[n++] = '/';
    for (; *path && n < 255; path++) fullpath[n++] = *path;
    fullpath[n] = '\0';
    path = fullpath;

    if ((mode & 0170000) == 0040000) {
        vfs_mkdir(path, mode & 0777);
    } else if ((mode & 0170000) == 0120000) {
        char target[256];
        int tlen = (len < 255) ? (int)len : 255;
        memcpy(target, data, tlen);
        target[tlen] = '\0';
        vfs_symlink(target, path);
    } else if ((mode & 0170000) == 0100000) {
        uint64_t pages = ((uint64_t)len + PAGE_SIZE - 1) / PAGE_SIZE;
        /* given back as it is read, the archive makes room for the file itself */
        if (boot_initrd_in_ram && pages > 2 * INITRD_STEP / PAGE_SIZE) pages = 2 * INITRD_STEP / PAGE_SIZE;
        if (pmm_free_pages() < pages + initrd_reserve_pages()) {
            skipped_files++;
            skipped_bytes += len;
            return;
        }
        if (vfs_kernel_install_step(path, data, len, INITRD_STEP, initrd_passed) != 0)
            kprintf(KERN_ERR "initrd: failed to install file: %s\n", path);
    }
    inode_apply_meta(path, uid, gid, mode);
}

void initrd_init(void)
{
    if (boot_initrd_start == 0 || boot_initrd_size == 0) {
        kprintf(KERN_WARN "initrd: no boot initramfs found\n");
        return;
    }

    uint64_t vaddr = PHYS_TO_VIRT(boot_initrd_start);

    kprintf(KERN_DEBUG "initrd: parsing cpio at 0x%llx (size %llu)\n", vaddr, boot_initrd_size);

    uint8_t *db = (uint8_t *)vaddr;
    kprintf(KERN_DEBUG "initrd: dump: %02x %02x %02x %02x %02x %02x %02x %02x\n",
            db[0], db[1], db[2], db[3], db[4], db[5], db[6], db[7]);

    uint64_t ptr = vaddr;
    uint64_t end = vaddr + boot_initrd_size;

    int verbose = cmdline_has("initrd.debug");
    unsigned long nfiles = 0;
    unsigned long nbytes = 0;

    while (ptr < end) {
        struct cpio_newc_header *hdr = (struct cpio_newc_header *)ptr;
        if (ptr + sizeof(*hdr) > end) break;

        if (hdr->c_magic[0] != '0' || hdr->c_magic[1] != '7' ||
            hdr->c_magic[2] != '0' || hdr->c_magic[3] != '7' ||
            hdr->c_magic[4] != '0' || hdr->c_magic[5] != '1') {
            kprintf(KERN_ERR "initrd: bad cpio magic\n");
            initrd_bad_magic = 1;
            break;
        }

        uint32_t namesize = parse_hex8(hdr->c_namesize);
        uint32_t filesize = parse_hex8(hdr->c_filesize);
        uint32_t mode     = parse_hex8(hdr->c_mode);
        uint32_t uid      = parse_hex8(hdr->c_uid);
        uint32_t gid      = parse_hex8(hdr->c_gid);

        if (ptr + sizeof(*hdr) + namesize > end) break;

        const char *name = (const char *)(ptr + sizeof(*hdr));

        /* Stop on TRAILER!!! */
        if (strcmp(name, "TRAILER!!!") == 0) break;

        /* Skip header and name, rounded up to 4 bytes */
        uint64_t data_offset = ptr + sizeof(*hdr) + namesize;
        data_offset = (data_offset + 3) & ~3ULL;

        if (data_offset + filesize > end) break;

        const uint8_t *data = (const uint8_t *)data_offset;

        if (strcmp(name, ".") != 0) {
            if (verbose)
                kprintf(KERN_DEBUG "initrd: extracted %s (size %u)\n", name, filesize);
            install(name, data, filesize, mode, uid, gid);
            nfiles++;
            nbytes += filesize;
        }

        /* Next header is after data, rounded up to 4 bytes */
        ptr = data_offset + filesize;
        ptr = (ptr + 3) & ~3ULL;
        initrd_give_back(ptr < end ? ptr : end);
    }
    initrd_give_back(end);

    initrd_files = nfiles - skipped_files;
    kprintf(KERN_INFO "initrd: %lu files, %lu bytes\n", nfiles - skipped_files, nbytes - skipped_bytes);
    if (skipped_files)
        kprintf(KERN_ERR "initrd: out of memory: %lu files (%lu MB) left out, %llu MB kept for the kernel\n",
                skipped_files, skipped_bytes >> 20, (initrd_reserve_pages() * PAGE_SIZE) >> 20);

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
    inode_apply_meta("/tmp", 0, 0, 01777);   /* root 1777 whatever the cpio entry or umask said */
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
        if (initrd_bad_magic) kout_s(&o, ", not a newc cpio past this point");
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
