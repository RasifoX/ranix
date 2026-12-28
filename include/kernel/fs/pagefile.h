/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_FS_PAGEFILE_H
#define KERNEL_FS_PAGEFILE_H

#include <kernel/vfs.h>
#include <kernel/sync.h>

/* A file's data as single pages behind a radix index, for the in-memory
 * filesystems. Nothing needs contiguous memory; a page never moves once it is in,
 * so a shared mapping stays valid while the file grows. Absent pages read as zero. */

typedef struct {
	int  (*charge)(void *ctx, uint64_t n);    /* 0 ok, nonzero: over the limit */
	void (*uncharge)(void *ctx, uint64_t n);
	/* memory kept free for the rest of the system, not a size: asked of a write
	 * and fallocate, which can be told ENOSPC, and not of a mapping's first
	 * touch, which gets its page as private memory does (it has no such answer) */
	int  reserve;
} pagefile_limit_t;

typedef struct pagefile pagefile_t;

/* limit may be NULL. inode->priv must be the result. */
pagefile_t *pagefile_new(const pagefile_limit_t *limit, void *ctx);
vfs_turn_t *pagefile_turn(pagefile_t *pf);   /* for the inode of the file */
void pagefile_evict(pagefile_t *pf);
/* a memfd, shared anonymous memory or SysV segment: /proc/meminfo Shmem counts it */
void pagefile_set_shmem(pagefile_t *pf);
uint64_t pagefile_shmem_total(void);

ssize_t  pagefile_read(vfs_file_t *f, void *buf, size_t len);
ssize_t  pagefile_write(vfs_file_t *f, const void *buf, size_t len);
uint64_t pagefile_mmap(vfs_file_t *f, off_t off);
int      pagefile_punch(vfs_inode_t *in, uint64_t off, uint64_t len);   /* fallocate PUNCH_HOLE */
int      pagefile_fallocate(vfs_inode_t *in, int mode, uint64_t off, uint64_t len);   /* fallocate mode 0 / KEEP_SIZE */
off_t    pagefile_seek_data(vfs_inode_t *in, off_t off, int hole);      /* lseek SEEK_DATA/SEEK_HOLE */
uint64_t pagefile_alloc_bytes(vfs_inode_t *in);                         /* st_blocks */
uint64_t pagefile_present(vfs_inode_t *in, uint64_t first, uint64_t last);   /* mincore, cachestat */
uint64_t pagefile_mmap_page(vfs_file_t *f, off_t off, int shared_write);   /* the fault path's */
int      pagefile_mmap_pages(vfs_file_t *f, const off_t *offs, int n, uint64_t *phys);   /* a window of them, those that are there */
int      pagefile_open(vfs_inode_t *inode, vfs_file_t *file, int flags);
int      pagefile_truncate(vfs_inode_t *inode, off_t len);

/* Are the file's data the pages of a pagefile? */
static inline int pagefile_is(const vfs_inode_t *in) { return in->fops && in->fops->mmap_page == pagefile_mmap_page; }

#endif
