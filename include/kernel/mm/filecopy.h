/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Shared mappings of files that have no page cache to map.
 * A file whose filesystem cannot hand out its own pages (ext2 with blocks
 * smaller than a page, FAT, ...) is mapped from copies of its pages. For
 * MAP_SHARED the bytes a process changes in those copies are written back to
 * the file on msync, munmap, a mapping laid over them, and when the address
 * space goes (exit, exec), as Linux does through its page cache. */
#ifndef KERNEL_MM_FILECOPY_H
#define KERNEL_MM_FILECOPY_H

#include <kernel/mm/vm.h>

struct vfs_file;

/* [va, va+len) of vs holds the file from off on: remember it, with a snapshot
 * of what the pages hold now. Takes a reference on f. 0 or -ENOMEM. */
int  filecopy_add(vm_space_t *vs, uint64_t va, uint64_t len, struct vfs_file *f, uint64_t off);
/* Write back what changed in [va, va+len). */
void filecopy_sync(vm_space_t *vs, uint64_t va, uint64_t len);
/* Write back, then forget [va, va+len): it is being unmapped or replaced. */
void filecopy_drop(vm_space_t *vs, uint64_t va, uint64_t len);
/* The file behind the copied page at va, held (fput it), and its offset; or NULL */
struct vfs_file *filecopy_file_at(vm_space_t *vs, uint64_t va, uint64_t *off);
/* mremap: [va, va+len) is about to move. begin makes it entries of its own and keeps
 * write-back out until end (0 or -ENOMEM: nothing changed, no end to call); moved,
 * with fault_lock held, says where the pages went. */
int  filecopy_move_begin(vm_space_t *vs, uint64_t va, uint64_t len);
void filecopy_moved(vm_space_t *vs, uint64_t va, uint64_t len, uint64_t to);
void filecopy_move_end(void);
int  filecopy_mkwrite(vm_space_t *vs, uint64_t va, uint64_t pa);
struct vfs_inode;
int  filecopy_swap_claim(struct vfs_inode *in);   /* swapon: no shared mapping writes back; sets swapfile */
void filecopy_isize_extended(struct vfs_inode *in, uint64_t was);   /* the file grew from was */   /* a first store: the file's blocks for that page, or the error */

#endif
