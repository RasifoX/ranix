/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* binfmt_misc: programs of other formats, each started by an interpreter that
 * root names (Linux Documentation/admin-guide/binfmt-misc.rst). Mounted at
 * /proc/sys/fs/binfmt_misc. "register" takes a rule,
 *
 *   :name:type:offset:magic:mask:interpreter:flags
 *
 * with any character for ':'; "status" and the file of each rule tell what is
 * there and take 0 (off), 1 (on) or -1 (away). The rules are the machine's:
 * every mount shows the same ones, and only its administrator changes them. */
#include <kernel/binfmt_misc.h>
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/vfs.h>

#define RULE_MIN     11      /* the shortest text that can be one */
#define RULE_MAX     1920
#define RULES_MAX    128     /* each execve may look at all of them */
#define SHOW_MAX     1200    /* a rule's file, two hex strings of BINFMT_MISC_HEAD bytes in it */

typedef struct rule {
	struct rule *next;
	uint64_t     id;                         /* never used twice: what an inode knows it by */
	char        *name, *interp;              /* these four point into text */
	char        *magic, *mask;               /* by extension: magic is that, a string; mask may be NULL */
	int          offset, size;
	uint8_t      by_ext, on;
	uint8_t      flags;                      /* BINFMT_MISC_* */
	vfs_file_t  *file;                       /* BINFMT_MISC_FIXED: the interpreter, opened when the rule was made */
	char         text[];
} rule_t;

static rule_t    *rules;                         /* the newest first, as they are tried */
static spinlock_t rules_lock = SPINLOCK_INIT;
static uint64_t   rule_ids;
static int        rules_n;
static int        rules_on = 1;
int binfmt_misc_active;                          /* there is a rule, and they are on: execve asks this first */

static void rule_free(rule_t *r)
{
	if (r->file) fput(r->file);
	kfree(r);
}

/* rules_lock is held */
static void active_update(void)
{
	__atomic_store_n(&binfmt_misc_active, rules_on && rules, __ATOMIC_RELAXED);
}

/* ── at execve ───────────────────────────────────────────── */

static int matches(const rule_t *r, const char *head, const char *ext)
{
	if (!r->on) return 0;
	if (r->by_ext) return ext && !strcmp(ext, r->magic);
	for (int i = 0; i < r->size; i++)
		if ((head[r->offset + i] ^ r->magic[i]) & (r->mask ? r->mask[i] : 0xff)) return 0;
	return 1;
}

/* Is the file at path, whose first bytes are head (BINFMT_MISC_HEAD of them,
 * zeros past its end), another program's to run? 1: *u says whose, and the
 * caller puts u->file. */
int binfmt_misc_find(const char *head, const char *path, binfmt_misc_t *u)
{
	const char *ext = NULL;
	for (const char *c = path; *c; c++) {
		if (*c == '.') ext = c + 1;
		else if (*c == '/') ext = NULL;
	}
	int hit = 0;
	uint64_t f = spin_lock_irq(&rules_lock);
	for (rule_t *r = rules_on ? rules : NULL; r && !hit; r = r->next) {
		if (!matches(r, head, ext)) continue;
		hit = 1;
		memcpy(u->interp, r->interp, strlen(r->interp) + 1);
		u->flags = r->flags;
		u->file = r->file;
		if (r->file) __atomic_add_fetch(&r->file->refcount, 1, __ATOMIC_RELAXED);
	}
	spin_unlock_irq(&rules_lock, f);
	return hit;
}

/* ── a rule's text ───────────────────────────────────────── */

/* the field at *at up to the delimiter, which becomes its end */
static char *field(char **at, char del)
{
	char *s = *at, *e = s;
	while (*e && *e != del) e++;
	if (!*e) return NULL;
	*e = '\0';
	*at = e + 1;
	return s;
}

static int hex(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	c |= 0x20;
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* \xHH becomes its byte, in place; the length */
static int unescape(char *s)
{
	char *o = s;
	for (char *c = s; *c; ) {
		if (c[0] == '\\' && c[1] == 'x' && hex(c[2]) >= 0 && hex(c[3]) >= 0) {
			*o++ = (char)(hex(c[2]) << 4 | hex(c[3]));
			c += 4;
		} else *o++ = *c++;
	}
	return (int)(o - s);
}

/* fills r from r->text, len bytes and a NUL: 0 or -EINVAL */
static int rule_parse(rule_t *r, size_t len)
{
	char *at = r->text, del;
	if (strlen(at) != len) return -EINVAL;   /* a zero byte is written \x00 */
	if (at[len - 1] == '\n') at[--len] = '\0';
	del = *at++;
	char *name = field(&at, del), *type = field(&at, del), *off = field(&at, del);
	char *magic = field(&at, del), *mask = field(&at, del), *interp = field(&at, del);
	if (!interp) return -EINVAL;

	if (!*name || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/') || strlen(name) > 255 ||
	    !strcmp(name, "register") || !strcmp(name, "status")) return -EINVAL;
	if ((type[0] != 'M' && type[0] != 'E') || type[1]) return -EINVAL;
	r->by_ext = type[0] == 'E';
	r->name = name;
	r->magic = magic;
	if (!*magic) return -EINVAL;
	if (r->by_ext) {
		if (strchr(magic, '/')) return -EINVAL;
	} else {
		for (; *off; off++) {
			if (*off < '0' || *off > '9' || r->offset >= BINFMT_MISC_HEAD) return -EINVAL;
			r->offset = r->offset * 10 + (*off - '0');
		}
		r->size = unescape(magic);
		if (r->offset + r->size > BINFMT_MISC_HEAD) return -EINVAL;
		if (*mask) {
			if (unescape(mask) != r->size) return -EINVAL;
			r->mask = mask;
		}
	}
	if (interp[0] != '/' || strlen(interp) >= BINFMT_MISC_INTERP) return -EINVAL;
	r->interp = interp;
	for (; *at; at++) {
		if (*at == 'P') r->flags |= BINFMT_MISC_ARGV0;
		else if (*at == 'O') r->flags |= BINFMT_MISC_OPEN;
		else if (*at == 'C') r->flags |= BINFMT_MISC_OPEN | BINFMT_MISC_CREDS;
		else if (*at == 'F') r->flags |= BINFMT_MISC_FIXED;
		else return -EINVAL;
	}
	return 0;
}

static ssize_t register_write(vfs_file_t *fl, const void *buf, size_t len)
{
	(void)fl;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (len < RULE_MIN || len > RULE_MAX) return -EINVAL;
	rule_t *r = kmalloc(sizeof(*r) + len + 1);
	if (!r) return -ENOMEM;
	memset(r, 0, sizeof(*r) + len + 1);
	int e = fop_copy_from(r->text, buf, len) ? -EFAULT : rule_parse(r, len);
	if (!e && (r->flags & BINFMT_MISC_FIXED)) e = vfs_open_exec(r->interp, NULL, 0, &r->file);
	if (!e) {
		r->on = 1;
		uint64_t f = spin_lock_irq(&rules_lock);
		for (rule_t *o = rules; o && !e; o = o->next) if (!strcmp(o->name, r->name)) e = -EEXIST;
		if (!e && rules_n >= RULES_MAX) e = -ENOSPC;
		if (!e) {
			rules_n++;
			r->id = ++rule_ids;
			r->next = rules;
			rules = r;
			active_update();
		}
		spin_unlock_irq(&rules_lock, f);
	}
	if (e) { rule_free(r); return e; }   /* outside the lock: the last hold on a file may sleep */
	return (ssize_t)len;
}

/* ── the files ───────────────────────────────────────────── */

/* What a file's priv is: a rule's id, or 0 for "status" */
static uint64_t file_id(const vfs_file_t *fl) { return *(const uint64_t *)fl->inode->priv; }

static ssize_t rule_write(vfs_file_t *fl, const void *buf, size_t len)
{
	char t[4] = "";
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (!len || len > sizeof(t) - 1) return -EINVAL;
	if (fop_copy_from(t, buf, len)) return -EFAULT;
	if (t[len - 1] == '\n') t[len - 1] = '\0';
	int v = !strcmp(t, "0") ? 0 : !strcmp(t, "1") ? 1 : !strcmp(t, "-1") ? -1 : 2;
	if (v == 2) return -EINVAL;

	uint64_t id = file_id(fl);
	rule_t *gone = NULL;
	uint64_t f = spin_lock_irq(&rules_lock);
	if (!id && v >= 0) rules_on = v;
	for (rule_t **at = &rules; *at && (id || v < 0); ) {
		rule_t *r = *at;
		if (id && r->id != id) { at = &r->next; continue; }
		if (v >= 0) { r->on = (uint8_t)v; break; }
		*at = r->next;
		rules_n--;
		r->next = gone;
		gone = r;
	}
	active_update();
	spin_unlock_irq(&rules_lock, f);
	while (gone) { rule_t *n = gone->next; rule_free(gone); gone = n; }
	return (ssize_t)len;
}

static int show_hex(char *o, int cap, const char *what, const char *b, int n)
{
	int k = ksnprintf(o, (size_t)cap, "%s ", what);
	for (int i = 0; i < n; i++) k += ksnprintf(o + k, (size_t)(cap - k), "%02x", (unsigned char)b[i]);
	return k + ksnprintf(o + k, (size_t)(cap - k), "\n");
}

static int show(const rule_t *r, char *o)
{
	int n = ksnprintf(o, SHOW_MAX, "%s\ninterpreter %s\nflags: %s%s%s%s\n", r->on ? "enabled" : "disabled", r->interp,
	                 r->flags & BINFMT_MISC_ARGV0 ? "P" : "", r->flags & BINFMT_MISC_OPEN ? "O" : "",
	                 r->flags & BINFMT_MISC_CREDS ? "C" : "", r->flags & BINFMT_MISC_FIXED ? "F" : "");
	if (r->by_ext) return n + ksnprintf(o + n, (size_t)(SHOW_MAX - n), "extension .%.255s\n", r->magic);
	n += ksnprintf(o + n, (size_t)(SHOW_MAX - n), "offset %d\n", r->offset);
	n += show_hex(o + n, SHOW_MAX - n, "magic", r->magic, r->size);
	if (r->mask) n += show_hex(o + n, SHOW_MAX - n, "mask", r->mask, r->size);
	return n;
}

static ssize_t rule_read(vfs_file_t *fl, void *buf, size_t len)
{
	char *o = kmalloc(SHOW_MAX);
	if (!o) return -ENOMEM;
	uint64_t id = file_id(fl);
	int n = -ENOENT;                             /* taken away since it was opened */
	uint64_t f = spin_lock_irq(&rules_lock);
	if (!id) n = ksnprintf(o, SHOW_MAX, "%s\n", rules_on ? "enabled" : "disabled");
	for (rule_t *r = rules; id && r; r = r->next) if (r->id == id) { n = show(r, o); break; }
	spin_unlock_irq(&rules_lock, f);
	ssize_t got = n;
	if (n >= 0) {
		got = fl->pos >= n ? 0 : n - (ssize_t)fl->pos;
		if ((size_t)got > len) got = (ssize_t)len;
		if (got && fop_copy_to(buf, o + fl->pos, (size_t)got)) got = -EFAULT;
		if (got > 0) fl->pos += got;
	}
	kfree(o);
	return got;
}

static vfs_fops_t register_fops = { .write = register_write };
static vfs_fops_t rule_fops     = { .read = rule_read, .write = rule_write };
static vfs_fops_t dir_fops;
static vfs_iops_t dir_iops;

#define INO_ROOT     1
#define INO_STATUS   2
#define INO_REGISTER 3
#define INO_RULE(id) (3 + (id))

static vfs_inode_t *new_inode(uint64_t ino, mode_t mode, vfs_fops_t *fops, uint64_t id)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	uint64_t *priv = kmalloc(sizeof(*priv));     /* goes with the inode */
	if (!in || !priv) { kfree(in); kfree(priv); return NULL; }
	memset(in, 0, sizeof(*in));
	*priv = id;
	in->ino = ino;
	in->mode = mode;
	in->nlink = S_ISDIR(mode) ? 2 : 1;
	in->refcount = 1;
	in->fops = fops;
	in->priv = priv;
	return in;
}

static vfs_inode_t *dir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (!strcmp(name, "status")) return new_inode(INO_STATUS, S_IFREG | 0644, &rule_fops, 0);
	if (!strcmp(name, "register")) return new_inode(INO_REGISTER, S_IFREG | 0200, &register_fops, 0);
	uint64_t id = 0, f = spin_lock_irq(&rules_lock);
	for (rule_t *r = rules; r && !id; r = r->next) if (!strcmp(r->name, name)) id = r->id;
	spin_unlock_irq(&rules_lock, f);
	return id ? new_inode(INO_RULE(id), S_IFREG | 0644, &rule_fops, id) : NULL;
}

static int dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	out->next_off = idx + 1;
	if (idx < 2) {
		out->ino = idx ? INO_REGISTER : INO_STATUS;
		out->mode = S_IFREG | (idx ? 0200 : 0644);
		strcpy(out->name, idx ? "register" : "status");
		return 0;
	}
	uint64_t f = spin_lock_irq(&rules_lock);
	const rule_t *r = rules;
	for (uint32_t i = 2; r && i < idx; i++) r = r->next;
	if (r) {
		out->ino = INO_RULE(r->id);
		out->mode = S_IFREG | 0644;
		strcpy(out->name, r->name);
	}
	spin_unlock_irq(&rules_lock, f);
	return r ? 0 : -1;
}

static vfs_iops_t dir_iops = { .lookup = dir_lookup, .readdir = dir_readdir };

static int binfmt_misc_mount(vfs_mount_t *mnt, void *data)
{
	(void)data;
	vfs_inode_t *root = new_inode(INO_ROOT, S_IFDIR | 0755, &dir_fops, 0);
	if (!root) return -ENOMEM;
	root->iops = &dir_iops;
	root->no_cache = 1;                          /* rules come and go */
	mnt->root = vfs_dentry_create(NULL, "/", root);
	if (!mnt->root) { kfree(root->priv); kfree(root); return -ENOMEM; }
	return 0;
}

void binfmt_misc_register(void)
{
	vfs_register_fs("binfmt_misc", binfmt_misc_mount);
}
