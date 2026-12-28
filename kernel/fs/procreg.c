/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The files of /proc that subsystems register while the kernel runs
 * (procreg.h). One list of paths; a directory is whatever path has more after
 * it, so nobody registers or removes directories.
 *
 * An inode here holds a copy of its path and no pointer to the entry: an open
 * file outlives its entry (the device it told about went away), and then reads
 * say ENODEV. The mutex is held while show or store runs, so an entry that
 * proc_entry_del took off the list is not in use any more.
 */
#include <kernel/fs/procreg.h>
#include <kernel/fs/textsnap.h>
#include <kernel/net/net.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>

#define PROCREG_PATH      128
#define PROCREG_STORE     256     /* the most one write may be */
#define PROCREG_MAX_ORDER 8       /* 4 KB << 8: as much as procfs.c's own files */
#define PROCREG_INO_BASE  (1ULL << 41)

static proc_entry_t *entries;
static mutex_t reg_lock = MUTEX_INIT;

void proc_entry_add(proc_entry_t *e)
{
	mutex_lock(&reg_lock);
	proc_entry_t **p = &entries;
	while (*p) p = &(*p)->next;      /* listings keep the order they came in */
	e->next = NULL;
	*p = e;
	mutex_unlock(&reg_lock);
}

void proc_entry_del(proc_entry_t *e)
{
	mutex_lock(&reg_lock);
	for (proc_entry_t **p = &entries; *p; p = &(*p)->next)
		if (*p == e) { *p = e->next; break; }
	mutex_unlock(&reg_lock);
}

int proc_parse_int(const char *text, long min, long max, long *out)
{
	while (*text == ' ' || *text == '\t') text++;
	int neg = *text == '-';
	if (neg) text++;
	if (*text < '0' || *text > '9') return -EINVAL;
	long v = 0;
	for (; *text >= '0' && *text <= '9'; text++) {
		v = v * 10 + (*text - '0');
		if (v > 0x7fffffffL + 1) return -EINVAL;
	}
	if (*text && *text != '\n' && *text != ' ' && *text != '\t') return -EINVAL;
	if (neg) v = -v;
	if (v < min || v > max) return -EINVAL;
	*out = v;
	return 0;
}

/* ---- names ---- */

static int entry_seen(const proc_entry_t *e) { return !e->ns || e->ns == current_net_ns(); }

/* What of path lies below dir, NULL when it is elsewhere */
static const char *below(const char *path, const char *dir)
{
	size_t n = strlen(dir);
	if (!n) return path;
	return strncmp(path, dir, n) == 0 && path[n] == '/' ? path + n + 1 : NULL;
}

static size_t first_len(const char *rest)
{
	size_t n = 0;
	while (rest[n] && rest[n] != '/') n++;
	return n;
}

static proc_entry_t *entry_find(const char *path)
{
	for (proc_entry_t *e = entries; e; e = e->next)
		if (strcmp(e->path, path) == 0 && entry_seen(e)) return e;
	return NULL;
}

/* The same number from stat and from the listing, for as long as the name is there */
static uint64_t path_ino(const char *path, size_t n)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)path[i]) * 16777619u;
	return PROCREG_INO_BASE | h;
}

/* ---- files ---- */

typedef struct { char path[PROCREG_PATH]; } reg_priv_t;

static int reg_fill(void *arg, char *buf, size_t sz)
{
	reg_priv_t *pv = arg;
	mutex_lock(&reg_lock);
	proc_entry_t *e = entry_find(pv->path);
	int r = -ENODEV;
	if (e) {
		kout_t o;
		kout_init(&o, buf, sz);
		if (e->show) e->show(e->arg, &o);
		r = o.len + 1 >= sz ? (int)sz : (int)o.len;    /* full: once more, with more room */
	}
	mutex_unlock(&reg_lock);
	return r;
}

static int reg_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)flags;
	textsnap_t *sn = kmalloc(sizeof *sn);
	if (!sn) return -ENOMEM;
	textsnap_init(sn);
	f->priv = sn;
	return 0;
}

static ssize_t reg_read(vfs_file_t *f, void *buf, size_t len)
{
	return textsnap_read(f->priv, f, buf, len, reg_fill, f->inode->priv, PROCREG_MAX_ORDER);
}

static ssize_t reg_write(vfs_file_t *f, const void *buf, size_t len)
{
	reg_priv_t *pv = f->inode->priv;
	if (len >= PROCREG_STORE) return -EINVAL;
	char *text = kmalloc(PROCREG_STORE);
	if (!text) return -ENOMEM;
	int r = -EFAULT;
	if (!fop_copy_from(text, buf, len)) {
		text[len] = 0;
		mutex_lock(&reg_lock);
		proc_entry_t *e = entry_find(pv->path);
		r = !e ? -ENODEV : !e->store ? -EPERM : e->store(e->arg, text, len);
		mutex_unlock(&reg_lock);
	}
	kfree(text);
	return r ? r : (ssize_t)len;
}

static int reg_close(vfs_file_t *f)
{
	textsnap_drop(f->priv);
	kfree(f->priv);
	f->priv = NULL;
	return 0;
}

static int reg_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = in->mode; out->nlink = in->nlink; out->size = 0;
	return 0;
}

static vfs_iops_t reg_file_iops = { .stat = reg_stat };
static vfs_fops_t reg_file_fops = { .open = reg_open, .read = reg_read, .write = reg_write, .close = reg_close };

/* ---- directories ---- */

static vfs_inode_t *reg_dir_lookup(vfs_inode_t *dir, const char *name)
{
	return procreg_lookup(((reg_priv_t *)dir->priv)->path, name);
}

static int reg_dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	return procreg_readdir(((reg_priv_t *)dir->priv)->path, NULL, idx, idx + 1, out);
}

static vfs_iops_t reg_dir_iops = { .lookup = reg_dir_lookup, .readdir = reg_dir_readdir, .stat = reg_stat };
static vfs_fops_t reg_dir_fops = { 0 };

vfs_inode_t *procreg_lookup(const char *dir, const char *name)
{
	size_t dn = strlen(dir), nn = strlen(name);
	if (dn + nn + 2 > PROCREG_PATH) return NULL;
	reg_priv_t *pv = kmalloc(sizeof *pv);
	if (!pv) return NULL;
	memcpy(pv->path, dir, dn);
	if (dn) pv->path[dn++] = '/';
	memcpy(pv->path + dn, name, nn + 1);

	int isdir = 0;
	mode_t mode = 0;
	mutex_lock(&reg_lock);
	for (proc_entry_t *e = entries; e && !mode; e = e->next) {
		if (!entry_seen(e)) continue;
		if (strcmp(e->path, pv->path) == 0) mode = S_IFREG | e->mode;
		else if (below(e->path, pv->path)) { mode = S_IFDIR | 0555; isdir = 1; }
	}
	mutex_unlock(&reg_lock);
	vfs_inode_t *in = mode ? kmalloc(sizeof *in) : NULL;
	if (!in) { kfree(pv); return NULL; }
	memset(in, 0, sizeof *in);
	in->ino = path_ino(pv->path, strlen(pv->path));
	in->mode = mode;
	in->nlink = isdir ? 2 : 1;
	in->refcount = 1;
	in->priv = pv;
	in->iops = isdir ? &reg_dir_iops : &reg_file_iops;
	in->fops = isdir ? &reg_dir_fops : &reg_file_fops;
	in->no_cache = (uint8_t)isdir;    /* its names come and go with their entries */
	in->lookup_copy = 1;
	return in;
}

/* rest's first name (n bytes) is new in dir: neither one of has nor brought by
 * an entry before e */
static int name_first(const char *dir, const char *const *has, const proc_entry_t *e, const char *rest, size_t n)
{
	for (; has && *has; has++)
		if (strlen(*has) == n && strncmp(*has, rest, n) == 0) return 0;
	for (const proc_entry_t *q = entries; q != e; q = q->next) {
		const char *qr = entry_seen(q) ? below(q->path, dir) : NULL;
		if (qr && first_len(qr) == n && strncmp(qr, rest, n) == 0) return 0;
	}
	return 1;
}

int procreg_readdir(const char *dir, const char *const *has, uint32_t idx, uint32_t cookie, vfs_dirent_t *out)
{
	int r = -1;
	mutex_lock(&reg_lock);
	for (proc_entry_t *e = entries; e && r; e = e->next) {
		const char *rest = entry_seen(e) ? below(e->path, dir) : NULL;
		if (!rest) continue;
		size_t n = first_len(rest);
		if (n >= sizeof out->name || !name_first(dir, has, e, rest, n) || idx--) continue;
		out->ino = path_ino(e->path, (size_t)(rest - e->path) + n);
		out->mode = rest[n] ? S_IFDIR | 0555 : S_IFREG | e->mode;
		out->next_off = cookie;
		memcpy(out->name, rest, n);
		out->name[n] = 0;
		r = 0;
	}
	mutex_unlock(&reg_lock);
	return r;
}
