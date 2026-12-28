/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A task's root, working directory and umask, shared between tasks made with
 * CLONE_FS and copied for the rest. See include/kernel/fs_struct.h. */
#include <kernel/fs_struct.h>
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

static fs_path_t slash_path = { .ref = -1, .s = "/" };

/* pid 1 inherits umask 022 from here; 0 would make every file world-writable */
fs_struct_t init_fs = { .users = 1, .lock = SPINLOCK_INIT, .cwd = &slash_path, .umask = 022 };

/* dir: a reference the new path takes */
static fs_path_t *path_new(vfs_file_t *dir, const char *s, size_t n)
{
	fs_path_t *c = kmalloc(sizeof(*c) + n + 1);
	if (!c) return NULL;
	c->ref = 1;
	c->dir = dir;
	memcpy(c->s, s, n);
	c->s[n] = '\0';
	return c;
}

static fs_path_t *path_hold(fs_path_t *c)
{
	if (c->ref >= 0) __atomic_add_fetch(&c->ref, 1, __ATOMIC_RELAXED);
	return c;
}

/* dir, called path, as a cwd; NULL: *e says why, and dir is let go */
static fs_path_t *cwd_new(vfs_file_t *dir, const char *path, int *e)
{
	size_t n = strlen(path);
	if (!dir && n == 1 && path[0] == '/') return &slash_path;
	fs_path_t *c = n + 1 > PATH_MAX ? NULL : path_new(dir, path, n);
	*e = n + 1 > PATH_MAX ? -ENAMETOOLONG : -ENOMEM;
	if (!c) fput(dir);
	return c;
}

void fs_path_put(fs_path_t *c)
{
	if (!c || c->ref < 0) return;
	if (__atomic_sub_fetch(&c->ref, 1, __ATOMIC_ACQ_REL) != 0) return;
	fput(c->dir);
	kfree(c);
}

fs_struct_t *fs_new(void)
{
	fs_struct_t *fs = kmalloc(sizeof(*fs));
	if (!fs) return NULL;
	memset(fs, 0, sizeof(*fs));
	fs->users = 1;
	fs->lock  = (spinlock_t)SPINLOCK_INIT;
	fs->cwd   = &slash_path;
	fs->umask = 022;
	return fs;
}

fs_struct_t *fs_copy(fs_struct_t *old)
{
	fs_struct_t *fs = fs_new();
	if (!fs || !old) return fs;
	uint64_t f = spin_lock_irq(&old->lock);   /* a sibling's chroot comes before this or after it */
	fs->cwd   = path_hold(old->cwd);
	fs->root  = old->root;      /* held by old: one more holder */
	vfs_root_dup(fs->root);
	fs->root_dir = vfs_file_hold(old->root_dir);
	fs->umask = old->umask;
	spin_unlock_irq(&old->lock, f);
	return fs;
}

int fs_unshare(struct process *p)
{
	process_t *t = (process_t *)p;
	fs_struct_t *old = t->fs;
	if (!old || old->users <= 1) return 0;
	fs_struct_t *own = fs_copy(old);
	if (!own) return -ENOMEM;
	uint64_t f = spin_lock_irq(&sched_lock);   /* fs_of_task reads it under this */
	t->fs = own;
	spin_unlock_irq(&sched_lock, f);
	fs_put(old);
	return 0;
}

fs_struct_t *fs_get(fs_struct_t *fs)
{
	uint64_t f = spin_lock_irq(&fs->lock);
	fs->users++;
	spin_unlock_irq(&fs->lock, f);
	return fs;
}

void fs_put(fs_struct_t *fs)
{
	if (!fs) return;
	uint64_t f = spin_lock_irq(&fs->lock);
	int last = (--fs->users == 0);
	spin_unlock_irq(&fs->lock, f);
	if (!last) return;
	fs_path_put(fs->cwd);
	fput(fs->root_dir);
	vfs_root_put(fs->root);
	kfree(fs);
}

fs_path_t *fs_cwd_get(fs_struct_t *fs)
{
	if (!fs) return &slash_path;
	uint64_t f = spin_lock_irq(&fs->lock);
	fs_path_t *c = path_hold(fs->cwd);
	spin_unlock_irq(&fs->lock, f);
	return c;
}

int fs_set_cwd(fs_struct_t *fs, vfs_file_t *dir, const char *path)
{
	int e;
	fs_path_t *c = cwd_new(dir, path, &e);
	if (!c) return e;
	uint64_t f = spin_lock_irq(&fs->lock);
	fs_path_t *old = fs->cwd;
	fs->cwd = c;
	spin_unlock_irq(&fs->lock, f);
	fs_path_put(old);
	return 0;
}

int fs_set_root(fs_struct_t *fs, void *root, vfs_file_t *root_dir, vfs_file_t *dir, const char *cwd)
{
	int e;
	fs_path_t *c = cwd_new(dir, cwd, &e);
	if (!c) { fput(root_dir); return e; }
	uint64_t f = spin_lock_irq(&fs->lock);
	void *was = fs->root;
	vfs_file_t *was_dir = fs->root_dir;
	fs_path_t *old = fs->cwd;
	fs->root = root;
	fs->root_dir = root_dir;
	fs->cwd  = c;
	spin_unlock_irq(&fs->lock, f);
	fput(was_dir);
	vfs_root_put(was);
	fs_path_put(old);
	return 0;
}

void *fs_root_of(struct process *p)
{
	process_t *t = (process_t *)p;
	return t && t->fs ? t->fs->root : NULL;
}

void *fs_root_get(struct process *p, vfs_mount_t **mnt)
{
	fs_struct_t *fs = p ? ((process_t *)p)->fs : NULL;
	*mnt = NULL;
	if (!fs || !fs->root) return NULL;
	uint64_t f = spin_lock_irq(&fs->lock);   /* a sibling's chroot lets go of root_dir */
	void *root = fs->root;
	*mnt = fs->root_dir ? fs->root_dir->mnt : NULL;
	spin_unlock_irq(&fs->lock, f);
	return root;
}

mode_t fs_umask_of(struct process *p)
{
	process_t *t = (process_t *)p;
	return t && t->fs ? t->fs->umask : 022;
}

/* exit takes p->fs under sched_lock, so a reference taken under it is safe */
fs_struct_t *fs_of_task(struct process *p)
{
	process_t *t = (process_t *)p;
	uint64_t f = spin_lock_irq(&sched_lock);
	fs_struct_t *fs = t->fs ? fs_get(t->fs) : NULL;
	spin_unlock_irq(&sched_lock, f);
	return fs;
}

/* nc (a reference given) becomes the cwd of fs, unless a chdir put another in place of
 * c meanwhile. */
static void cwd_put_in(fs_struct_t *fs, fs_path_t *c, fs_path_t *nc)
{
	uint64_t f = spin_lock_irq(&fs->lock);
	int swapped = fs->cwd == c;
	if (swapped) fs->cwd = nc;
	spin_unlock_irq(&fs->lock, f);
	fs_path_put(swapped ? c : nc);   /* the fs's reference, or the only one */
}

/* The same with dir (a reference given), called s; without memory the cwd stays. */
static void cwd_swap(fs_struct_t *fs, fs_path_t *c, vfs_file_t *dir, const char *s, size_t n)
{
	fs_path_t *nc = path_new(dir, s, n);
	if (nc) cwd_put_in(fs, c, nc);
	else fput(dir);
}

/* dir (a reference given) holds the root of fs open in place of was, unless another
 * root came meanwhile. */
static void root_swap(fs_struct_t *fs, vfs_file_t *was, vfs_file_t *dir, const void *root)
{
	uint64_t f = spin_lock_irq(&fs->lock);
	int swapped = fs->root_dir == was && fs->root == root;
	if (swapped) fs->root_dir = dir;
	spin_unlock_irq(&fs->lock, f);
	fput(swapped ? was : dir);
}

void fs_settle(fs_struct_t *fs)
{
	fs_path_t *c = fs_cwd_get(fs);
	const void *root = fs ? fs->root : NULL;
	int bare = root && !fs->root_dir;
	vfs_file_t *dir;
	if (fs && (bare || !c->dir) && vfs_open_dir("/", &dir) == 0) {
		if (bare) root_swap(fs, NULL, vfs_file_hold(dir), root);
		if (c->dir) fput(dir);
		else cwd_swap(fs, c, dir, c->s, strlen(c->s));
	}
	fs_path_put(c);
}

int fs_enter_mnt_ns(fs_struct_t *fs, const mnt_namespace_t *ns)
{
	fs_path_t *c = fs_cwd_get(fs), *nc = NULL;
	vfs_file_t *was = fs->root_dir;   /* fs is the new table's task's own */
	vfs_file_t *dir = c->dir ? vfs_dir_reopen(c->dir, ns) : NULL;
	if (dir && !(nc = path_new(dir, c->s, strlen(c->s)))) fput(dir);
	vfs_file_t *root = was ? vfs_dir_reopen(was, ns) : NULL;
	int short_of = (c->dir && !nc) || (was && !root);
	if (!short_of) {
		if (nc) cwd_put_in(fs, c, nc);
		if (root) root_swap(fs, was, root, fs->root);
	} else {
		if (nc) fs_path_put(nc);
		fput(root);
	}
	fs_path_put(c);
	return short_of ? -ENOMEM : 0;
}

/* fs's cwd at or under old is called by its place under new from now on. */
static void fs_rename_one(fs_struct_t *fs, const char *old, size_t on, const char *new)
{
	fs_path_t *c = fs_cwd_get(fs);
	const char *s = c->s;
	if (strncmp(s, old, on) != 0 || (s[on] != '\0' && s[on] != '/')) { fs_path_put(c); return; }
	size_t nn = strlen(new), rest = strlen(s + on);
	if (nn == 1 && new[0] == '/' && rest) nn = 0;   /* under "/": no doubled slash */
	char *buf = nn + rest + 1 <= PATH_MAX ? kmalloc(nn + rest + 1) : NULL;
	if (buf) {
		memcpy(buf, new, nn);
		memcpy(buf + nn, s + on, rest + 1);
		cwd_swap(fs, c, vfs_file_hold(c->dir), buf, nn + rest);
		kfree(buf);
	}
	fs_path_put(c);
}

/* getcwd's answer follows a rename of directory old to new (both as tasks under
 * root see them); the cwd itself is the directory, and goes with it anyway.
 * Tasks with another root name these directories differently and are left alone. */
static void fs_move_cwds_in(void *root, const void *mnt_ns, const char *old, const char *new)
{
	size_t on = strlen(old);
	if (on <= 1) return;               /* "/" is never renamed */
	for (int i = task_next(0); i >= 0; i = task_next(i + 1)) {
		process_t *p = proc_get(i);
		if (!p) continue;
		int ours = !mnt_ns || (p->mnt_ns ? (const void *)p->mnt_ns : (const void *)&init_mnt_ns) == mnt_ns;
		fs_struct_t *fs = ours ? fs_of_task(p) : NULL;
		proc_put(p);
		if (!fs) continue;
		if (fs->root == root) fs_rename_one(fs, old, on, new);
		fs_put(fs);
	}
}

void fs_rename_cwds(void *root, const char *old, const char *new)
{
	fs_move_cwds_in(root, NULL, old, new);
}

/* mount(MS_MOVE): the same for the tasks of that mount namespace whose cwd is
 * in the mount that moved. */
void fs_move_cwds(void *root, const void *mnt_ns, const char *old, const char *new)
{
	fs_move_cwds_in(root, mnt_ns, old, new);
}
