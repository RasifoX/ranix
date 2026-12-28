/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_FS_STRUCT_H
#define KERNEL_FS_STRUCT_H

#include <uapi/types.h>
#include <kernel/sync.h>

/*
 * A task's place in the file tree: its root, its working directory and its
 * umask. Tasks made with CLONE_FS (threads, Chromium's chroot helper) share
 * one, so a chdir, chroot or umask by one is seen by all of them, as on Linux;
 * every other new task gets a copy. unshare(CLONE_FS) takes a private copy.
 *
 * The working directory is an open directory, held: names in it are looked up
 * there, wherever it is moved and whatever is mounted over its path. s is what
 * getcwd shows, and no more. The pair is immutable: a chdir puts a new one in
 * place under the lock, and a reader takes a reference (fs_cwd_get), so a
 * sibling's chdir can never be read half-written.
 */
struct vfs_file;
struct mnt_namespace;
typedef struct fs_path {
	int  ref;        /* -1: static, never freed */
	struct vfs_file *dir;   /* NULL: the root, not opened yet (fs_settle) */
	char s[];        /* absolute, as the task sees it under its root */
} fs_path_t;

typedef struct fs_struct {
	int        users;
	spinlock_t lock;   /* users, root and cwd; inside sched_lock */
	void      *root;   /* vfs_dentry_t*; NULL = the global "/" */
	struct vfs_file *root_dir;   /* it held open, so that its mount stays (umount -l); NULL: the global one, or not opened yet */
	fs_path_t *cwd;
	mode_t     umask;
} fs_struct_t;

#define CLONE_FS 0x00000200   /* share root, cwd and umask (Linux value) */

struct process;

extern fs_struct_t init_fs;               /* the boot task's; never freed */

fs_struct_t *fs_new(void);                   /* root "/", cwd "/", umask 022 */
fs_struct_t *fs_copy(fs_struct_t *fs);       /* a private copy; NULL: out of memory */
fs_struct_t *fs_get(fs_struct_t *fs);
void         fs_put(fs_struct_t *fs);
int          fs_unshare(struct process *p);  /* p, the caller, gets a copy of its own; 0, -12 */

fs_path_t   *fs_cwd_get(fs_struct_t *fs);    /* "/" if fs is NULL; release with fs_path_put */
void         fs_path_put(fs_path_t *c);
/* dir's reference is the cwd's from here on, or let go; path names it. 0, -12, -36 */
int          fs_set_cwd(fs_struct_t *fs, struct vfs_file *dir, const char *path);
/* root, held, is fs's from here on; so are root_dir's and dir's references, or they
 * are let go. An error changes nothing else. */
int          fs_set_root(fs_struct_t *fs, void *root, struct vfs_file *root_dir, struct vfs_file *dir, const char *cwd);
void         fs_settle(fs_struct_t *fs);     /* a root or a cwd known by name only: opened, as the caller's root is now */
void         fs_enter_mnt_ns(fs_struct_t *fs, const struct mnt_namespace *ns);   /* fs's task has a table of its own: root and cwd go over to it */
void         fs_rename_cwds(void *root, const char *old, const char *new);   /* after a directory rename */
void         fs_move_cwds(void *root, const void *mnt_ns, const char *old, const char *new);   /* after MS_MOVE */

/* the calling task's (or any task's own) view, NULL-safe for kernel tasks */
void        *fs_root_of(struct process *p);
/* The root (NULL: the boot root) and the mount it was opened through, as one: its mnt_id,
 * VFS_MNT_NONE when it was reached through none, 0 when that is not known */
void        *fs_root_get(struct process *p, uint32_t *mnt);
mode_t       fs_umask_of(struct process *p);
/* another task's fs, held against its exit; release with fs_put */
fs_struct_t *fs_of_task(struct process *p);

#endif
